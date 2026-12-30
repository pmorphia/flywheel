#include "flywheel/diagnostic.hpp"
#include "flywheel/frontend.hpp"
#include "flywheel/jvm.hpp"
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <llvm/Config/llvm-config.h>
#include <llvm/Support/DynamicLibrary.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/Program.h>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#ifdef FW_JIT
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <llvm/ExecutionEngine/Orc/LLJIT.h>
#include <llvm/Support/MemoryBuffer.h>
#include <atomic>
#include <mutex>
#include <thread>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif
#endif

namespace fs = std::filesystem;
extern "C" int64_t (*fw_hot_hook)(int64_t); // runtime/runtime.cpp
namespace {
int execute(const std::string &executable, const std::vector<std::string> &args) {
    std::vector<llvm::StringRef> refs;
    refs.emplace_back(executable);
    for (auto &a : args)
        refs.emplace_back(a);
    std::string error;
    int result = llvm::sys::ExecuteAndWait(executable, refs, std::nullopt, {}, 0, 0, &error);
    if (!error.empty())
        std::cerr << error << '\n';
    return result < 0 ? 1 : result;
}
#ifdef _WIN32
// Runs the program the way execute does, tied to this process: ending flywheel (a terminal
// closing, a test harness killing it) ends the program too. Defined at the end of the file.
int executeTied(const std::string &executable, const std::vector<std::string> &args);
#else
int executeTied(const std::string &executable, const std::vector<std::string> &args) {
    return execute(executable, args);
}
#endif
struct Temp {
    fs::path path;
    Temp() {
        for (int i = 0; i < 100; ++i) {
            auto name =
                "flywheel-" +
                std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "-" +
                std::to_string(i);
            std::error_code ec;
            auto p = fs::temp_directory_path() / name;
            if (fs::create_directory(p, ec)) {
                path = p;
                return;
            }
        }
        throw std::runtime_error("cannot create temporary directory");
    }
    ~Temp() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};
fs::path runtimePath(const char *executable) {
    // Installed binaries locate the archive relative to the executable; build-tree binaries use
    // CMake's path.
    auto found = llvm::sys::findProgramByName(executable);
    auto binary = fs::absolute(found ? fs::path(*found) : fs::path(executable));
#ifdef _WIN32
    auto installed = binary.parent_path() / ".." / "lib" / "flywheel_runtime.lib";
#else
    auto installed = binary.parent_path() / ".." / "lib" / "libflywheel_runtime.a";
#endif
    if (fs::exists(installed))
        return installed;
    if (fs::exists(FW_RUNTIME))
        return FW_RUNTIME;
    throw std::runtime_error("cannot locate Flywheel runtime archive");
}
std::string desktopPath(const fs::path &runtime) {
#ifdef _WIN32
    auto name = "flywheel_desktop.dll";
#elif defined(__APPLE__)
    auto name = "libflywheel_desktop.dylib";
#else
    auto name = "libflywheel_desktop.so";
#endif
    auto installed = runtime.parent_path() / name;
    if (fs::exists(installed))
        return fs::absolute(installed).string();
    return FW_DESKTOP_BACKEND;
}
// --hot was given; without the in-process JIT the program runs without hot reload.
bool hotRequested = false;
#ifdef FW_JIT
// Hot reload (--hot). The first compile records the program in `state`; the program runs in a
// forked child that still has the compiler, the JIT, and `load`. At each hot.reload() call the
// child checks whether a source file of the program changed; if so, a background thread
// recompiles the whole program as a reload (fw::HotReload), and a later hot.reload() links the
// result into a new JITDylib beside the running code and points the changed functions' slots at
// the new ones. Nothing else is touched: globals, objects, and the call stack carry on.
struct HotSession {
    bool active = false;
    fw::HotReload state;
    std::function<fw::Program()> load;
    fw::Options options;
    std::string filename;
    llvm::orc::LLJIT *jit = nullptr;
    std::map<std::string, fs::file_time_type> stamps;
    std::chrono::steady_clock::time_point checked;
    // 0 idle, 1 compiling, 2 compiled, 3 failed (the worker sets 2 and 3)
    std::atomic<int> status{0};
    std::string object, failure;
    fw::HotReload next;
    std::vector<std::string> changed;
} hot;
void reportError(const fw::Error &e, const std::string &filename);
std::map<std::string, fs::file_time_type> hotStamps() {
    std::map<std::string, fs::file_time_type> out;
    for (auto &[prefix, file] : hot.state.files) {
        std::error_code ec;
        if (hot.state.prefixes.count(prefix))
            if (auto time = fs::last_write_time(file, ec); !ec)
                out[file] = time;
    }
    return out;
}
void hotCompile() {
    hot.next = hot.state;
    hot.next.generation = hot.state.generation + 1;
    try {
        auto program = hot.load();
        auto options = hot.options;
        options.objectData = &hot.object;
        options.hot = &hot.next;
        std::vector<fw::Error> warnings;
        options.warnings = &warnings; // already reported by the first compile
        fw::compile(program, hot.filename, options);
        hot.status = 2;
    } catch (const fw::Error &e) {
        std::ostringstream text;
        auto &file = e.loc.file.empty() ? hot.filename : e.loc.file;
        text << file << ":" << e.loc.line << ":" << e.loc.column << ": error: " << e.what();
        hot.failure = text.str();
        hot.status = 3;
    } catch (const std::exception &e) {
        hot.failure = e.what();
        hot.status = 3;
    }
}
bool hotInstall() {
    auto generation = std::to_string(hot.next.generation);
    auto dylib = hot.jit->createJITDylib("hot" + generation);
    if (!dylib) {
        hot.failure = llvm::toString(dylib.takeError());
        return false;
    }
    dylib->addToLinkOrder(hot.jit->getMainJITDylib());
    auto buffer = llvm::MemoryBuffer::getMemBufferCopy(hot.object, "hot" + generation + ".o");
    if (auto error = hot.jit->addObjectFile(*dylib, std::move(buffer))) {
        hot.failure = llvm::toString(std::move(error));
        return false;
    }
    std::vector<std::pair<void **, void *>> slots;
    for (auto &name : hot.next.reloaded) {
        auto function = hot.jit->lookup(*dylib, name + ".hot" + generation);
        if (!function) {
            hot.failure = llvm::toString(function.takeError());
            return false;
        }
        auto slot = hot.jit->lookup(hot.jit->getMainJITDylib(), "hot." + name);
        if (!slot) {
            hot.failure = llvm::toString(slot.takeError());
            return false;
        }
        slots.emplace_back(slot->toPtr<void **>(), function->toPtr<void *>());
    }
    for (auto &[slot, function] : slots)
        *slot = function;
    hot.state.generation = hot.next.generation;
    return true;
}
std::string hotNames(const std::vector<std::string> &files) {
    std::string out;
    for (auto &file : files)
        out += (out.empty() ? "" : ", ") + fs::path(file).filename().string();
    return out;
}
extern "C" int64_t hotPoll(int64_t) {
    if (hot.status == 2) {
        hot.status = 0;
        if (hotInstall())
            std::cerr << "flywheel: reloaded " << hotNames(hot.changed) << " ("
                      << hot.next.reloaded.size() << " functions)\n";
        else
            std::cerr << "flywheel: cannot reload " << hotNames(hot.changed) << ": "
                      << hot.failure << "\n";
        return hot.status == 0 && hot.state.generation == hot.next.generation;
    }
    if (hot.status == 3) {
        hot.status = 0;
        std::cerr << "flywheel: not reloaded (the program keeps running the old code):\n"
                  << hot.failure << "\n";
    }
    if (hot.status != 0)
        return 0;
    auto now = std::chrono::steady_clock::now();
    if (now - hot.checked < std::chrono::milliseconds(250))
        return 0;
    hot.checked = now;
    auto stamps = hotStamps();
    if (stamps == hot.stamps)
        return 0;
    hot.changed.clear();
    for (auto &[file, time] : stamps)
        if (!hot.stamps.count(file) || hot.stamps.at(file) != time)
            hot.changed.push_back(file);
    hot.stamps = stamps;
    hot.status = 1;
    std::thread(hotCompile).detach();
    return 0;
}
// Runs a compiled object without linking it: the runtime is part of this executable and its fw_*
// symbols are exported for the JIT. The program runs in a child process, so traps and crashes
// behave as they would in a built executable. Returns nullopt when the JIT is unavailable.
std::optional<int> runInProcess(const std::string &object, std::vector<std::string> arguments,
                                const std::vector<std::string> &libraries) {
    std::cout.flush();
    std::cerr.flush();
    std::fflush(nullptr);
    // The child loads the libraries and links the program itself: a library may start threads when
    // it is loaded (Go's runtime does), and threads do not survive a fork. What goes wrong before
    // the program starts comes back through a pipe: "J" when the JIT is unavailable, or "L" and
    // a message.
    int report[2];
    if (pipe(report) != 0)
        return std::nullopt;
    [[maybe_unused]] pid_t parent = getpid();
    pid_t child = fork();
    if (child < 0) {
        close(report[0]);
        close(report[1]);
        return std::nullopt;
    }
    if (child == 0) {
        close(report[0]);
#ifdef __linux__
        // Stop the program (and free e.g. its listening sockets) if the driver is killed.
        prctl(PR_SET_PDEATHSIG, SIGTERM);
        if (getppid() != parent)
            _exit(1);
#endif
        auto fail = [&](const std::string &what) {
            for (size_t sent = 0; sent < what.size();) {
                auto n = write(report[1], what.data() + sent, what.size() - sent);
                if (n < 0 && errno != EINTR)
                    break;
                sent += n > 0 ? static_cast<size_t>(n) : 0;
            }
            _exit(1);
        };
        // Native imports are shared libraries, loaded globally so the JIT resolves their symbols.
        for (auto &library : libraries) {
            std::string error;
            if (llvm::sys::DynamicLibrary::LoadLibraryPermanently(library.c_str(), &error))
                fail("Lcannot load native module " + library + ": " + error);
        }
        auto jit = llvm::orc::LLJITBuilder().create();
        std::optional<llvm::orc::ExecutorAddr> entry;
        if (jit) {
            auto buffer = llvm::MemoryBuffer::getMemBufferCopy(object, "program.o");
            if (auto error = (*jit)->addObjectFile(std::move(buffer)))
                llvm::consumeError(std::move(error));
            else if (auto symbol = (*jit)->lookup("main"))
                entry = *symbol;
            else
                llvm::consumeError(symbol.takeError());
        } else
            llvm::consumeError(jit.takeError());
        if (!entry)
            fail("J");
        close(report[1]);
        if (hot.active) {
            hot.jit = jit->get();
            fw_hot_hook = hotPoll;
            hot.stamps = hotStamps();
            hot.checked = std::chrono::steady_clock::now();
        }
        std::vector<char *> argv;
        for (auto &argument : arguments)
            argv.push_back(argument.data());
        argv.push_back(nullptr);
        std::exit(
            entry->toPtr<int (*)(int, char **)>()(static_cast<int>(arguments.size()), argv.data()));
    }
    close(report[1]);
    std::string failed;
    char buffer[512];
    for (ssize_t n; (n = read(report[0], buffer, sizeof buffer)) != 0;) {
        if (n > 0)
            failed.append(buffer, static_cast<size_t>(n));
        else if (errno != EINTR)
            break;
    }
    close(report[0]);
    int status = 0;
    while (waitpid(child, &status, 0) < 0)
        if (errno != EINTR)
            return 1;
    if (failed == "J")
        return std::nullopt;
    if (!failed.empty())
        throw std::runtime_error(failed.substr(1));
    if (WIFEXITED(status))
        return WEXITSTATUS(status);
    // Report a crash the way a shell would, rather than exiting with a bare status.
    int signal = WIFSIGNALED(status) ? WTERMSIG(status) : 0;
    std::cerr << "flywheel: program terminated by signal " << signal;
    if (auto name = signal ? strsignal(signal) : nullptr)
        std::cerr << " (" << name << ")";
    std::cerr << '\n';
    return 128 + signal;
}
#endif
// --web logs each step of the build to stderr, prefixed `flywheel: web:`, with the time since
// the build started.
auto webStart = std::chrono::steady_clock::now();
std::ostream &webLog() {
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                                    webStart)
                  .count();
    return std::cerr << "flywheel: web: [" << ms << " ms] ";
}
std::string webBytes(std::uintmax_t bytes) {
    std::ostringstream out;
    if (bytes >= 1024 * 1024)
        out << (bytes * 10 / (1024 * 1024)) / 10.0 << " MB";
    else if (bytes >= 1024)
        out << (bytes * 10 / 1024) / 10.0 << " KB";
    else
        out << bytes << " B";
    return out.str();
}
std::string webQuote(const std::string &arg) {
    if (!arg.empty() && arg.find_first_of(" \t'\"$\\") == std::string::npos)
        return arg;
    std::string quoted = "'";
    for (char c : arg)
        quoted += c == '\'' ? std::string("'\\''") : std::string(1, c);
    return quoted + "'";
}
// The installed web runtime (lib/web) or the build tree's.
fs::path webRuntimePath(const char *executable) {
    auto found = llvm::sys::findProgramByName(executable);
    auto binary = fs::absolute(found ? fs::path(*found) : fs::path(executable));
    auto installed = binary.parent_path() / ".." / "lib" / "web" / "libflywheel_runtime.a";
    webLog() << "looking for the web runtime: " << installed.lexically_normal().string()
             << (fs::exists(installed) ? " (found)" : " (missing)") << '\n';
    if (fs::exists(installed))
        return installed;
    webLog() << "looking for the web runtime: "
             << (*FW_WEB_RUNTIME ? FW_WEB_RUNTIME : "(no build-tree runtime compiled in)")
             << (*FW_WEB_RUNTIME && fs::exists(FW_WEB_RUNTIME) ? " (found)" : " (missing)")
             << '\n';
    if (*FW_WEB_RUNTIME && fs::exists(FW_WEB_RUNTIME))
        return FW_WEB_RUNTIME;
    throw std::runtime_error("--web: this Flywheel has no web runtime (it was built without "
                             "Emscripten; rebuild it with Emscripten installed)");
}
// The page `flywheel --web` writes around the program: a canvas filling the window (SDL and
// Aperture draw into #canvas) and a console that shows what the program prints.
const char *webShell = R"html(<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>{{{ FW_TITLE }}}</title>
<style>
  html, body { margin: 0; height: 100%; background: #111; color: #ddd; overflow: hidden;
               font: 13px ui-monospace, SFMono-Regular, Menlo, Consolas, monospace; }
  body { display: flex; align-items: center; justify-content: center; }
  /* The canvas fills the page: sized by CSS, SDL makes the window that size and follows the
     browser window, and Aperture scales a fixed-size game to fit. Until the program draws, it
     is invisible but keeps its size (display: none would read as 0x0). */
  #canvas { display: block; outline: none; width: 100vw; height: 100vh; }
  #canvas:not(.used) { visibility: hidden; position: absolute; }
  #output { position: fixed; inset: auto 0 0 0; max-height: 40vh; overflow: auto; margin: 0;
            padding: 8px 12px; white-space: pre-wrap; background: rgba(0, 0, 0, .75); }
  #output:empty { display: none; }
  body:not(.graphics) #output { inset: 0; max-height: none; background: none; }
  #status { position: fixed; top: 50%; left: 0; right: 0; text-align: center; }
  #status:empty { display: none; }
</style>
</head>
<body>
<canvas id="canvas" tabindex="-1" oncontextmenu="event.preventDefault()"></canvas>
<div id="status">Loading…</div>
<pre id="output"></pre>
<script>
  // Everything the page does is logged to the browser's developer console as [flywheel].
  var fwStart = performance.now();
  function fwLog() {
    var args = Array.prototype.slice.call(arguments);
    args.unshift('[flywheel ' + (performance.now() - fwStart).toFixed(1) + ' ms]');
    console.log.apply(console, args);
  }
  fwLog('page loaded:', location.href);
  fwLog('user agent:', navigator.userAgent);
  fwLog('window', innerWidth + 'x' + innerHeight, 'devicePixelRatio', devicePixelRatio,
        'screen', screen.width + 'x' + screen.height);
  fwLog('WebAssembly:', typeof WebAssembly === 'object',
        'cross-origin isolated:', !!self.crossOriginIsolated,
        'hardware threads:', navigator.hardwareConcurrency);
  (function () {
    try {
      var probe = document.createElement('canvas').getContext('webgl2');
      if (!probe) { fwLog('WebGL 2: unavailable'); return; }
      var info = probe.getExtension('WEBGL_debug_renderer_info');
      fwLog('WebGL 2: available;', 'renderer:',
            info ? probe.getParameter(info.UNMASKED_RENDERER_WEBGL) : probe.getParameter(probe.RENDERER),
            'vendor:', info ? probe.getParameter(info.UNMASKED_VENDOR_WEBGL) : probe.getParameter(probe.VENDOR),
            'max texture:', probe.getParameter(probe.MAX_TEXTURE_SIZE));
      fwLog('WebGL 2 extensions:', (probe.getSupportedExtensions() || []).join(' '));
      var lose = probe.getExtension('WEBGL_lose_context');
      if (lose) lose.loseContext();
    } catch (e) { fwLog('WebGL 2 probe failed:', e); }
  })();
  window.addEventListener('error', function (e) {
    fwLog('uncaught error:', e.message, 'at', e.filename + ':' + e.lineno + ':' + e.colno, e.error);
  });
  window.addEventListener('unhandledrejection', function (e) { fwLog('unhandled rejection:', e.reason); });
  window.addEventListener('resize', function () {
    fwLog('window resized to', innerWidth + 'x' + innerHeight, 'devicePixelRatio', devicePixelRatio);
  });
  document.addEventListener('visibilitychange', function () { fwLog('page visibility:', document.visibilityState); });
  window.addEventListener('focus', function () { fwLog('window focused'); });
  window.addEventListener('blur', function () { fwLog('window lost focus'); });
  window.addEventListener('pagehide', function () { fwLog('page hidden (closing or navigating away)'); });
  ['keydown', 'pointerdown', 'touchstart'].forEach(function (type) {
    window.addEventListener(type, function first(e) {
      fwLog('first ' + type + ' (browsers allow audio from here on):', e.key || e.pointerType || '');
      window.removeEventListener(type, first, true);
    }, true);
  });
  var output = document.getElementById('output'), statusLine = document.getElementById('status');
  function show(text, error) {
    var line = document.createElement('span');
    if (error) line.style.color = '#f88';
    line.textContent = text.replace(/\x1b\[[0-9;]*m/g, '') + '\n';
    output.appendChild(line);
    output.scrollTop = output.scrollHeight;
  }
  var Module = {
    canvas: (function () {
      var canvas = document.getElementById('canvas');
      canvas.addEventListener('webglcontextlost', function (e) {
        fwLog('WebGL context lost', e.statusMessage || '');
        show('The WebGL context was lost; reload the page.', true);
        e.preventDefault();
      });
      canvas.addEventListener('webglcontextrestored', function () { fwLog('WebGL context restored'); });
      canvas.addEventListener('webglcontextcreationerror', function (e) {
        fwLog('WebGL context creation failed:', e.statusMessage || '(no reason given)');
      });
      canvas.addEventListener('focus', function () { fwLog('canvas focused'); });
      canvas.addEventListener('blur', function () { fwLog('canvas lost focus'); });
      // The drawing buffer's size (width/height attributes) and the size it is shown at.
      new MutationObserver(function () {
        fwLog('canvas drawing buffer is now', canvas.width + 'x' + canvas.height,
              'shown at', canvas.clientWidth + 'x' + canvas.clientHeight, 'CSS px');
      }).observe(canvas, { attributes: true, attributeFilter: ['width', 'height', 'style', 'class'] });
      if (typeof ResizeObserver === 'function')
        new ResizeObserver(function (entries) {
          var box = entries[0].contentRect;
          fwLog('canvas element resized to', Math.round(box.width) + 'x' + Math.round(box.height),
                'CSS px; drawing buffer', canvas.width + 'x' + canvas.height);
        }).observe(canvas);
      return canvas;
    })(),
    print: function (text) { console.log(text); show(text); },
    printErr: function (text) { console.error(text); show(text, true); },
    setStatus: function (text) {
      if (text) fwLog('status:', text);
      statusLine.textContent = text.replace(/\(\d+\/\d+\)/, '');
    },
    monitorRunDependencies: function (left) { fwLog('run dependencies left:', left); },
    preInit: [function () { fwLog('preInit'); }],
    onRuntimeInitialized: function () {
      fwLog('main() starts');
      statusLine.textContent = '';
      fwFrames();
    },
    onExit: function (status) { fwRunning = false; fwLog('program exited with status', status); },
    onAbort: function (what) {
      fwRunning = false; fwLog('aborted:', what);
      statusLine.textContent = ''; show('Stopped: ' + what, true);
    }
  };
  // Frames per second, every five seconds, while the program runs.
  var fwRunning = true;
  function fwFrames() {
    var frames = 0, since = performance.now();
    function tick(now) {
      ++frames;
      if (now - since >= 5000) {
        var canvas = Module.canvas;
        fwLog('frames:', (frames * 1000 / (now - since)).toFixed(1), 'per second;',
              'canvas', canvas.width + 'x' + canvas.height,
              typeof HEAP8 !== 'undefined' ? 'memory ' + (HEAP8.length >> 20) + ' MB' : '');
        frames = 0; since = now;
      }
      if (fwRunning) requestAnimationFrame(tick);
    }
    requestAnimationFrame(tick);
  }
  // The program draws once it makes a GL context; until then the page is a console.
  var getContext = HTMLCanvasElement.prototype.getContext;
  HTMLCanvasElement.prototype.getContext = function (type, attributes) {
    var main = this.id === 'canvas';
    if (main) { this.classList.add('used'); document.body.classList.add('graphics'); }
    var context = getContext.apply(this, arguments);
    if (main)
      fwLog('getContext(' + type + ')', attributes ? JSON.stringify(attributes) : '',
            context ? 'succeeded' : 'FAILED', 'canvas', this.width + 'x' + this.height,
            'shown at', this.clientWidth + 'x' + this.clientHeight);
    return context;
  };
</script>
{{{ SCRIPT }}}
</body>
</html>
)html";
// --web: compiles for wasm32, links with emcc against the web runtime, and writes OUTPUT.html (with
// OUTPUT.js and OUTPUT.wasm beside it, and OUTPUT.data with the program's files), or only the .js
// and .wasm when OUTPUT ends in .js. The program's directory is preloaded at /app and is the
// working directory, so relative paths (assets, data files) work as they do natively. Blocking
// calls that wait for the next frame or for time to pass yield to the browser through Asyncify.
int buildWeb(const std::string &filename, fw::Program program, fw::Options options,
             std::string output, const char *argv0) {
    webStart = std::chrono::steady_clock::now();
    webLog() << "building " << (filename.empty() ? std::string("<stdin>") : filename)
             << " for the browser (Flywheel " << FW_VERSION << ", -O" << options.optimization
             << (options.debug ? ", -g" : "") << ")\n";
    auto runtime = webRuntimePath(argv0);
    std::error_code sizeError;
    webLog() << "web runtime: " << runtime.string() << " ("
             << webBytes(fs::file_size(runtime, sizeError)) << ")\n";
    auto emcc = fw::emscriptenTool("em++");
    webLog() << "Emscripten: " << emcc << '\n';
    webLog() << "native imports: " << program.foreign.size() << '\n';
    for (auto &m : program.foreign)
        webLog() << "  " << m.language << " module " << m.source << '\n';
    auto foreign = fw::buildForeign(program.foreign, false, true);
    for (auto &input : foreign.inputs)
        webLog() << "  native object: " << input << '\n';
    for (auto &flag : foreign.flags)
        webLog() << "  native link flag: " << flag << '\n';
    Temp temp;
    webLog() << "temporary directory: " << temp.path.string() << '\n';
    auto object = temp.path / "program.o";
    options.object = object.string();
    options.relocatable = true;
    webLog() << "compiling to wasm32 (wasm32-unknown-emscripten): " << object.string() << '\n';
    fw::compile(program, filename, options);
    webLog() << "compiled: " << object.string() << " ("
             << webBytes(fs::file_size(object, sizeError)) << ")\n";
    bool pseudo = filename.empty() || filename[0] == '<' || filename[0] == '[' ||
                  filename.find("://") != std::string::npos;
    auto stem = pseudo ? std::string("program") : fs::path(filename).stem().string();
    fs::path target = fs::absolute(output.empty() ? stem : output);
    auto extension = target.extension().string();
    if (extension != ".html" && extension != ".js")
        target += ".html";
    // The build writes OUTPUT.js, which may be a module the program imports.
    for (auto &m : program.foreign)
        if (m.language == "js" && fs::weakly_canonical(m.source) ==
                                      fs::weakly_canonical(fs::path(target).replace_extension(".js")))
            throw fw::Error(m.loc, "--web would overwrite " + m.source +
                                       " with the program's own script; choose another name with -o");
    fs::create_directories(target.parent_path());
    webLog() << "output: " << target.string()
             << (extension == ".js" ? " (script only, no page)" : " (page)") << '\n';
    std::vector<std::string> link = {object.string()};
    link.insert(link.end(), foreign.inputs.begin(), foreign.inputs.end());
    link.insert(link.end(), {runtime.string(), "-o", target.string()});
    // The runtime uses C++ exceptions inside; Asyncify works with Emscripten's JS-based ones.
    link.insert(link.end(), {"-fexceptions", "-sASYNCIFY=1", "-sASYNCIFY_STACK_SIZE=1048576",
                             "-sSTACK_SIZE=4MB", "-sALLOW_MEMORY_GROWTH=1",
                             "-sMAXIMUM_MEMORY=4GB", "-sFORCE_FILESYSTEM=1",
                             "-sEXIT_RUNTIME=1", "-sMIN_WEBGL_VERSION=2",
                             "-sMAX_WEBGL_VERSION=2", "-Wno-version-check"});
    link.push_back(options.debug ? "-g" : options.optimization >= 3 ? "-O3" : "-O2");
    link.insert(link.end(), foreign.flags.begin(), foreign.flags.end());
    // The program's directory, minus version control and build output, becomes /app.
    if (!pseudo) {
        auto directory = fs::absolute(filename).parent_path();
        std::uintmax_t bytes = 0;
        std::size_t files = 0;
        std::error_code ec;
        webLog() << "collecting files under " << directory.string() << " for /app\n";
        for (auto it = fs::recursive_directory_iterator(directory, ec);
             it != fs::recursive_directory_iterator(); it.increment(ec)) {
            auto name = it->path().filename().string();
            if (it->is_directory() && (name == ".git" || name == "node_modules" ||
                                       name.rfind("build", 0) == 0)) {
                link.push_back("--exclude-file=" + it->path().string());
                webLog() << "  skipping directory " << it->path().string() << '\n';
                it.disable_recursion_pending();
            } else if (it->is_regular_file(ec)) {
                // Earlier web builds (this one's included) are not part of the program: their
                // .wasm and .data, and the .js and .html beside a .wasm of the same name.
                auto path = it->path();
                auto ext = path.extension();
                auto wasm = fs::path(path).replace_extension(".wasm");
                bool built = ext == ".wasm" || ext == ".data" ||
                             ((ext == ".js" || ext == ".html") &&
                              (fs::exists(wasm, ec) || (path.parent_path() == target.parent_path() &&
                                                        path.stem() == target.stem())));
                if (built) {
                    link.push_back("--exclude-file=" + path.string());
                    webLog() << "  skipping earlier web build file " << path.string() << '\n';
                } else {
                    auto size = it->file_size(ec);
                    bytes += size;
                    ++files;
                    webLog() << "  preloading " << path.lexically_relative(directory).string()
                             << " (" << webBytes(size) << ")\n";
                }
            }
        }
        if (bytes > 256u * 1024 * 1024)
            std::cerr << "flywheel: warning: --web preloads " << (bytes >> 20) << " MB from "
                      << directory.string() << " (everything under the program's directory)\n";
        link.push_back("--preload-file=" + directory.string() + "@/app");
        webLog() << "preloading " << files << " files, " << webBytes(bytes) << ", at /app\n";
    } else {
        webLog() << "no program directory to preload (the program is not a file)\n";
    }
    auto pre = temp.path / "pre.js";
    // Query parameters named in capitals (page.html?APERTURE_FRAMES=60) are environment
    // variables; the rest (?arg=a&arg=b) are program arguments.
    // Under node, the .data file is found beside the script rather than in the working
    // directory. The file packager runs before --pre-js code, so this goes ahead of everything.
    auto externPre = temp.path / "extern-pre.js";
    std::ofstream(externPre)
        << "var Module = typeof Module !== 'undefined' ? Module : {};\n"
           "var fwLog = typeof fwLog === 'function' ? fwLog : function () {\n"
           "  var args = Array.prototype.slice.call(arguments);\n"
           "  args.unshift('[flywheel]');\n"
           "  console.error.apply(console, args);\n"
           "};\n"
           "fwLog('script starting', typeof process === 'object' ? '(node ' + process.version + ')' : '(browser)');\n"
           "if (typeof process === 'object' && typeof __dirname === 'string' && !Module.locateFile)\n"
           "  Module.locateFile = function (path) { return require('path').join(__dirname, path); };\n"
           "(function (locate) {\n"
           "  Module.locateFile = function (path, prefix) {\n"
           "    var found = locate ? locate(path, prefix) : prefix + path;\n"
           "    fwLog('loading', path, 'from', found);\n"
           "    return found;\n"
           "  };\n"
           "})(Module.locateFile);\n";
    link.push_back("--extern-pre-js=" + externPre.string());
    std::ofstream(pre)
        << "Module.preRun = (Module.preRun || []).concat(function () {\n"
           "  fwLog('preRun');\n"
           "  try { FS.mkdirTree('/app'); } catch (e) {}\n"
           "  FS.chdir('/app');\n"
           "  fwLog('working directory', FS.cwd());\n"
           "  if (typeof location === 'object' && location.search) {\n"
           "    new URLSearchParams(location.search).forEach(function (value, name) {\n"
           "      if (/^[A-Z][A-Z0-9_]*$/.test(name)) { ENV[name] = value; fwLog('environment', name + '=' + value); }\n"
           "    });\n"
           "  }\n"
           "});\n"
           "(function (initialized) {\n"
           "  Module.onRuntimeInitialized = function () {\n"
           "    fwLog('runtime initialized');\n"
           "    try {\n"
           "      var count = 0, bytes = 0;\n"
           "      (function walk(dir) {\n"
           "        FS.readdir(dir).forEach(function (name) {\n"
           "          if (name === '.' || name === '..') return;\n"
           "          var path = dir + '/' + name, stat = FS.stat(path);\n"
           "          if (FS.isDir(stat.mode)) walk(path); else { ++count; bytes += stat.size; }\n"
           "        });\n"
           "      })('/app');\n"
           "      fwLog('/app holds', count, 'files,', bytes, 'bytes');\n"
           "    } catch (e) { fwLog('cannot list /app:', e); }\n"
           "    if (initialized) initialized();\n"
           "  };\n"
           "})(Module.onRuntimeInitialized);\n"
           "Module.postRun = (Module.postRun || []).concat(function () { fwLog('postRun'); });\n"
           "if (typeof location === 'object' && location.search && !Module.arguments)\n"
           "  Module.arguments = new URLSearchParams(location.search).getAll('arg');\n"
           "fwLog('program arguments', JSON.stringify(Module.arguments || []));\n";
    link.push_back("--pre-js=" + pre.string());
    if (extension != ".js") {
        std::string shell = webShell;
        auto at = shell.find("{{{ FW_TITLE }}}");
        shell.replace(at, 16, pseudo ? std::string("Flywheel") : stem);
        auto shellFile = temp.path / "shell.html";
        std::ofstream(shellFile) << shell;
        link.push_back("--shell-file=" + shellFile.string());
        webLog() << "page shell: " << shellFile.string() << '\n';
    }
    webLog() << "pre-js: " << pre.string() << ", extern-pre-js: " << externPre.string() << '\n';
    {
        auto &line = webLog() << "linking with emcc:";
        line << ' ' << webQuote(emcc);
        for (auto &arg : link)
            line << ' ' << webQuote(arg);
        line << '\n';
    }
    auto linkStart = std::chrono::steady_clock::now();
    if (int linked = execute(emcc, link)) {
        webLog() << "emcc failed with status " << linked << '\n';
        return linked;
    }
    webLog() << "linked in "
             << std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - linkStart)
                    .count()
             << " ms\n";
    // emcc's minifier writes `<!doctypehtml>`, which some tools do not recognize as HTML.
    if (extension != ".js") {
        std::ifstream in(target, std::ios::binary);
        std::string page((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        in.close();
        if (page.rfind("<!doctypehtml>", 0) == 0) {
            page.replace(0, 14, "<!DOCTYPE html>");
            std::ofstream(target, std::ios::binary) << page;
            webLog() << "rewrote <!doctypehtml> to <!DOCTYPE html> in " << target.string() << '\n';
        }
    }
    for (auto ext : {".html", ".js", ".wasm", ".data"}) {
        auto file = fs::path(target).replace_extension(ext);
        if (fs::exists(file, sizeError))
            webLog() << "  " << file.string() << " (" << webBytes(fs::file_size(file, sizeError))
                     << ")\n";
    }
    webLog() << "done\n";
    std::cerr << "flywheel: wrote " << target.string()
              << (extension == ".js" ? "" : " (serve its directory over HTTP to open it)") << '\n';
    return 0;
}
// Compiles `load()` and runs it (run, desktop, serve, desktop+serve), links it (build), or only
// checks it (check). `load` is called again when the in-process JIT is unavailable, because
// compilation consumes a program. `runSeconds`, when set, receives how long the program ran (not
// counting compilation).
// --jar: compile to Java bytecode in a .jar (src/jvm.cpp) instead of natively; with --native, put
// native code in the jar.
bool jarRequested = false, nativeRequested = false;
int compileProgram(const std::string &command, const std::string &filename,
                   const std::function<fw::Program()> &load, const fw::Options &base,
                   const std::string &output, const std::vector<std::string> &programArguments,
                   const char *argv0, double *runSeconds = nullptr) {
    auto program = load();
    if (!base.web && command != "check")
        for (auto &m : program.foreign)
            if (m.language == "js")
                throw fw::Error(m.loc, "import js needs --web (flywheel --web FILE): JavaScript runs in "
                                       "programs built for the browser");
    if (jarRequested && nativeRequested)
        for (auto &m : program.foreign)
            if (m.language == "go")
                throw fw::Error(m.loc, "import go does not work with --jar: Go's runtime cannot be loaded "
                                       "into the Java process");
    if (jarRequested && command == "check") {
        fw::checkJar(program, filename, base, nativeRequested);
        return 0;
    }
    if (jarRequested && !nativeRequested) {
        auto options = base;
        if (command != "build")
            options.entry = command;
        fw::compileJar(program, filename, options, output);
        return 0;
    }
    if (!jarRequested && !program.javaClasses.empty()) {
        auto &[name, loc] = *program.javaClasses.begin();
        throw fw::Error(loc, "import java " + name + " needs --jar (flywheel --jar FILE)");
    }
    auto timed = [&](auto &&run) {
        auto start = std::chrono::steady_clock::now();
        auto status = run();
        if (runSeconds)
            *runSeconds =
                std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        return status;
    };
    if (command == "check") {
        auto options = base;
        options.entry = "check";
        fw::compile(program, filename, options);
        return 0;
    }
    if (base.web)
        return buildWeb(filename, std::move(program), base, output, argv0);
    auto runtime = runtimePath(argv0);
    auto options = base;
    options.desktopBackend = desktopPath(runtime);
    if (command == "desktop" || command == "serve" || command == "desktop+serve")
        options.entry = command;
    bool runs = command != "build" && !jarRequested;
    options.relocatable = !runs;
#ifdef FW_JIT
    if (runs) {
        std::string object;
        auto jit = options;
        jit.objectData = &object;
        auto libraries = fw::buildForeign(program.foreign, true).inputs;
        if (hotRequested) {
            hot.state = {};
            hot.active = true;
            hot.load = load;
            hot.options = options;
            hot.filename = filename;
            jit.hot = &hot.state;
        }
        fw::compile(program, filename, jit);
        std::vector<std::string> arguments{filename};
        arguments.insert(arguments.end(), programArguments.begin(), programArguments.end());
        if (auto status = timed([&] { return runInProcess(object, arguments, libraries); }))
            return *status;
        program = load();
    }
#endif
    if (hotRequested && runs)
        std::cerr << "flywheel: --hot needs the in-process JIT, which is not available here; "
                     "running without hot reload\n";
    auto foreign = fw::buildForeign(program.foreign, false);
    Temp temp;
#ifdef _WIN32
    auto object = temp.path / "program.obj";
#else
    auto object = temp.path / "program.o";
#endif
    options.object = object.string();
    if (!jarRequested)
        fw::compile(program, filename, options);
#ifdef _WIN32
    std::string suffix = jarRequested ? ".dll" : ".exe";
#else
    std::string suffix = jarRequested ? ".so" : "";
#endif
    auto binary =
        runs || jarRequested ? temp.path / ("program" + suffix)
             : fs::absolute(output.empty() ? fs::path(filename).stem().string() + suffix : output);
    std::vector<std::string> link;
#ifdef _MSC_VER
    // Bcrypt (entropy) and Crypt32 (root certificates) serve the bundled Mbed TLS.
    link = {"/nologo", "/MD",        object.string(), runtime.string(), "/Fe:" + binary.string(),
            "/link",   "Ws2_32.lib", "Bcrypt.lib",    "Crypt32.lib"};
    if (options.debug)
        link.insert(link.begin() + 2, "/Zi");
    if (jarRequested)
        link.insert(link.begin(), "/LD");
#else
    link = {object.string(), runtime.string(), "-o", binary.string(), "-pthread"};
    if (*FW_LINKER_FLAG)
        link.push_back(FW_LINKER_FLAG);
    if (options.debug)
        link.push_back("-g");
    if (jarRequested) {
        // A library for the JVM. Its own symbols come first, as the JVM has a main of its own.
        link.push_back("-shared");
#if !defined(_WIN32) && !defined(__APPLE__)
        link.push_back("-Wl,-Bsymbolic");
#endif
    }
#endif
#if defined(_WIN32) && !defined(_MSC_VER)
    for (auto library : {"-lws2_32", "-lbcrypt", "-lcrypt32"})
        link.push_back(library);
#endif
#if !defined(_MSC_VER) && !defined(__APPLE__)
    // Drop the parts of the runtime (SQLite, TLS, ...) a program does not use.
    link.push_back("-Wl,--gc-sections");
#endif
#if !defined(_WIN32) && !defined(__APPLE__)
    link.push_back("-ldl");
#endif
    // Native imports: their objects or static libraries, and the system libraries they need.
#ifdef _MSC_VER
    auto at = std::find(link.begin(), link.end(), "/link");
    link.insert(at, foreign.inputs.begin(), foreign.inputs.end());
    for (auto &flag : foreign.flags)
        if (flag.size() > 4 && flag.compare(flag.size() - 4, 4, ".lib") == 0)
            link.push_back(flag);
#else
    link.insert(link.begin() + 2, foreign.inputs.begin(), foreign.inputs.end());
    link.insert(link.end(), foreign.flags.begin(), foreign.flags.end());
#endif
    if (jarRequested) {
        fw::compileNativeJar(program, filename, options, output, [&] {
            if (execute(FW_CXX, link))
                throw std::runtime_error("the jar's native code could not be linked");
            return binary.string();
        });
        return 0;
    }
    int linked = execute(FW_CXX, link);
    if (linked)
        return linked;
    if (runs)
        return timed([&] { return executeTied(binary.string(), programArguments); });
    return 0;
}
// The virtual file holding --source code; diagnostics name it <source>.
std::string &sourceFile() {
    static std::string path;
    return path;
}
// The --source code itself, for excerpts.
std::string &sourceText() {
    static std::string text;
    return text;
}
// Where the last error of the source file being compiled is kept (`flywheel --error`), or ""
// for code that is not a local file (--source, standard input, URLs).
std::string &errorRecord() {
    static std::string path;
    return path;
}
std::string &errorSource() {
    static std::string path;
    return path;
}
// A compile error: its location and message, then the source line with the column marked.
void reportError(const fw::Error &e, const std::string &filename) {
    auto file = e.loc.file.empty() ? filename : e.loc.file;
    fw::diag::Sources sources;
    if (!sourceFile().empty() && file == sourceFile()) {
        file = "<source>";
        sources.files["<source>"] = sourceText();
    }
    fw::diag::Report r;
    r.kind = fw::diag::Report::Compile;
    r.message = e.what();
    r.docs = fw::diag::docsFor("", r.message);
    fw::diag::Frame f;
    f.file = file;
    f.line = e.loc.line;
    f.col = e.loc.column;
    r.frames.push_back(f);
    std::cout.flush();
    std::cerr << fw::diag::render(r, fw::diag::color(), &sources) << std::flush;
    if (!errorRecord().empty())
        fw::diag::writeRecord(errorRecord(), errorSource(), r);
}
// Decodes a JSON string literal ("a\nb" -> a, newline, b); nullopt if the text is not one.
std::optional<std::string> jsonString(const std::string &json) {
    if (json.size() < 2 || json.front() != '"' || json.back() != '"')
        return std::nullopt;
    std::string out;
    auto utf8 = [&](unsigned v) {
        if (v < 0x80)
            out += char(v);
        else if (v < 0x800)
            out += char(0xc0 | (v >> 6)), out += char(0x80 | (v & 63));
        else if (v < 0x10000)
            out += char(0xe0 | (v >> 12)), out += char(0x80 | ((v >> 6) & 63)),
                out += char(0x80 | (v & 63));
        else
            out += char(0xf0 | (v >> 18)), out += char(0x80 | ((v >> 12) & 63)),
                out += char(0x80 | ((v >> 6) & 63)), out += char(0x80 | (v & 63));
    };
    for (size_t i = 1; i + 1 < json.size(); ++i) {
        char c = json[i];
        if (c != '\\') {
            out += c;
            continue;
        }
        if (++i + 1 >= json.size())
            return std::nullopt;
        switch (json[i]) {
        case 'n':
            out += '\n';
            break;
        case 't':
            out += '\t';
            break;
        case 'r':
            out += '\r';
            break;
        case 'b':
            out += '\b';
            break;
        case 'f':
            out += '\f';
            break;
        case 'u': {
            if (i + 4 >= json.size())
                return std::nullopt;
            unsigned v = std::stoul(json.substr(i + 1, 4), nullptr, 16);
            i += 4;
            if (v >= 0xd800 && v < 0xdc00 && i + 6 < json.size() && json[i + 1] == '\\' &&
                json[i + 2] == 'u') {
                unsigned low = std::stoul(json.substr(i + 3, 4), nullptr, 16);
                v = 0x10000 + ((v - 0xd800) << 10) + (low - 0xdc00);
                i += 6;
            }
            utf8(v);
            break;
        }
        default:
            out += json[i];
        }
    }
    return out;
}
// A recorded top-level return: "type\njson" (see fw_return_record), or nullopt.
std::optional<std::pair<std::string, std::string>> readReturn(const fs::path &path) {
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return std::nullopt;
    std::ostringstream text;
    text << in.rdbuf();
    auto all = text.str();
    auto newline = all.find('\n');
    if (newline == std::string::npos)
        return std::nullopt;
    return std::make_pair(all.substr(0, newline), all.substr(newline + 1));
}
void setEnvironment(const char *name, const std::string &value) {
#ifdef _WIN32
    _putenv_s(name, value.c_str());
#else
    setenv(name, value.c_str(), 1);
#endif
}
std::string duration(double seconds) {
    char buffer[32];
    if (seconds < 1e-3)
        std::snprintf(buffer, sizeof buffer, "%.0f us", seconds * 1e6);
    else if (seconds < 1)
        std::snprintf(buffer, sizeof buffer, "%.2f ms", seconds * 1e3);
    else
        std::snprintf(buffer, sizeof buffer, "%.3f s", seconds);
    return buffer;
}
bool testFile(const fs::path &path) {
    auto name = path.filename().string(), extension = path.extension().string();
    if (extension != ".fw" && extension != ".fly")
        return false;
    auto stem = path.stem().string();
    return stem.rfind("test_", 0) == 0 ||
           (stem.size() > 5 && stem.compare(stem.size() - 5, 5, "_test") == 0);
}
// Prints line coverage per source file (test files excluded) and writes coverage.lcov.
void reportCoverage(const std::string &path) {
    std::map<std::string, std::map<int, int64_t>> files;
    std::ifstream in(path);
    std::string line;
    while (std::getline(in, line)) {
        auto a = line.find('\t'), b = line.rfind('\t');
        if (a == std::string::npos || a == b)
            continue;
        auto file = line.substr(0, a);
        if (testFile(file))
            continue;
        files[file][std::stoi(line.substr(a + 1, b - a - 1))] += std::stoll(line.substr(b + 1));
    }
    if (files.empty()) {
        std::cout << "coverage: no lines outside test files were compiled\n";
        return;
    }
    std::ofstream lcov("coverage.lcov");
    size_t allLines = 0, allHit = 0;
    std::cout << "coverage:\n";
    for (auto &[file, lines] : files) {
        size_t hit = 0;
        lcov << "SF:" << file << "\n";
        for (auto &[number, count] : lines) {
            hit += count > 0;
            lcov << "DA:" << number << "," << count << "\n";
        }
        lcov << "LF:" << lines.size() << "\nLH:" << hit << "\nend_of_record\n";
        allLines += lines.size();
        allHit += hit;
        std::string missed;
        for (auto &[number, count] : lines)
            if (!count)
                missed += (missed.empty() ? "" : ",") + std::to_string(number);
        auto relative = fs::relative(file).string();
        std::cout << "  " << relative << "  " << hit << "/" << lines.size() << " lines ("
                  << (lines.empty() ? 100 : hit * 100 / lines.size()) << "%)";
        if (!missed.empty())
            std::cout << "  missed: " << missed;
        std::cout << "\n";
    }
    std::cout << "  total  " << allHit << "/" << allLines << " lines (" << allHit * 100 / allLines
              << "%); wrote coverage.lcov\n";
}
// Test mode: appends a runner that calls every zero-argument `test_*` function of the file
// (with setup/teardown fixtures) and fails if any of them throws. Returns the number of tests.
size_t addTestRunner(fw::Program &program) {
    // Test functions of the file itself are those of the first loaded module ($m0$).
    std::vector<std::pair<std::string, std::string>> tests;
    // Fixtures: setup/teardown run around each test, setup_all/teardown_all once.
    std::set<std::string> fixtures;
    for (auto &f : program.functions) {
        if (f.name.rfind("$m0$test_", 0) == 0 && f.params.empty() && f.owner.empty())
            tests.emplace_back(f.name, f.name.substr(4));
        for (std::string fixture : {"setup", "teardown", "setup_all", "teardown_all"})
            if (f.name == "$m0$" + fixture && f.params.empty() && f.owner.empty())
                fixtures.insert(fixture);
    }
    std::string runner = "int __fw_failed = 0\n";
    if (fixtures.count("setup_all"))
        runner += "__fw_fixture_setup_all()\n";
    for (size_t i = 0; i < tests.size(); ++i) {
        std::string body = "        __fw_test_" + std::to_string(i) + "()\n";
        if (fixtures.count("setup"))
            body = "        __fw_fixture_setup()\n" + body;
        if (fixtures.count("teardown"))
            body = "    try\n" + body + "    finally\n        __fw_fixture_teardown()\n    end\n";
        else
            body = body.substr(4);
        runner += "try\n" + body + "    print \"  ok   " + tests[i].second +
                  "\"\ncatch Error __fw_error\n    print \"  FAIL " + tests[i].second +
                  ": \" + __fw_error.message\n    __fw_failed += 1\nend\n";
    }
    if (fixtures.count("teardown_all"))
        runner += "__fw_fixture_teardown_all()\n";
    runner += "if __fw_failed > 0 do\n    throw AssertionError(string(__fw_failed) + "
              "\" of " +
              std::to_string(tests.size()) + " test(s) failed\")\nend\n";
    auto extra = fw::Parser(fw::lex(runner)).parse();
    std::function<void(fw::Expr &)> rename = [&](fw::Expr &e) {
        if (e.kind == "name" && e.text.rfind("__fw_test_", 0) == 0)
            e.text = tests.at(std::stoul(e.text.substr(10))).first;
        else if (e.kind == "name" && e.text.rfind("__fw_fixture_", 0) == 0)
            e.text = "$m0$" + e.text.substr(13);
        for (auto &a : e.args)
            if (a)
                rename(*a);
    };
    std::function<void(std::vector<fw::SP> &)> statements = [&](std::vector<fw::SP> &body) {
        for (auto &st : body) {
            if (st->expr)
                rename(*st->expr);
            if (st->target)
                rename(*st->target);
            statements(st->body);
            statements(st->other);
            statements(st->finalizer);
            for (auto &c : st->catches)
                statements(c);
        }
    };
    statements(extra.body);
    // Before the first top-level `return`, so a program that returns a page (--desktop,
    // --serve) runs its tests before showing it; at the end otherwise.
    auto at = std::find_if(program.body.begin(), program.body.end(),
                           [](const fw::SP &st) { return st && st->kind == "return"; });
    for (auto &st : extra.body)
        at = std::next(program.body.insert(at, std::move(st)));
    return tests.size();
}
// flywheel --test: runs every zero-argument `test_*` function in test_*.fw / *_test.fw files.
int runTests(std::vector<std::string> paths, const fw::Options &options, const char *argv0) {
    if (paths.empty())
        paths.push_back(".");
    std::vector<fs::path> files;
    for (auto &path : paths) {
        std::error_code ec;
        if (fs::is_directory(path, ec)) {
            for (auto it = fs::recursive_directory_iterator(path, ec);
                 !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
                auto name = it->path().filename().string();
                if (it->is_directory() && (name == "build" || (!name.empty() && name[0] == '.')))
                    it.disable_recursion_pending();
                else if (it->is_regular_file() && testFile(it->path()))
                    files.push_back(it->path());
            }
        } else if (fs::is_regular_file(path, ec))
            files.push_back(path);
        else {
            std::cerr << "flywheel: no such test file or directory: " << path << '\n';
            return 2;
        }
    }
    std::sort(files.begin(), files.end());
    if (files.empty()) {
        std::cerr << "flywheel: no test files found (test_*.fw or *_test.fw)\n";
        return 1;
    }
    int failedFiles = 0;
    size_t total = 0;
    // Programs append "file<TAB>line<TAB>count" lines to this file when they exit.
    Temp coverageDirectory;
    auto coverageFile = (coverageDirectory.path / "coverage.tsv").string();
    if (options.coverage) {
#ifdef _WIN32
        _putenv_s("FW_COVERAGE_FILE", coverageFile.c_str());
#else
        setenv("FW_COVERAGE_FILE", coverageFile.c_str(), 1);
#endif
    }
    for (auto &file : files) {
        auto filename = file.string();
        std::cout << filename << '\n' << std::flush;
        auto load = [&]() {
            auto program = fw::loadProgram(filename);
            total += addTestRunner(program);
            return program;
        };
        try {
            if (compileProgram("run", filename, load, options, "", {}, argv0) != 0)
                ++failedFiles;
        } catch (const fw::Error &e) {
            reportError(e, filename);
            ++failedFiles;
        } catch (const std::exception &e) {
            std::cerr << "flywheel: error: " << e.what() << '\n';
            ++failedFiles;
        }
    }
    std::cout << files.size() << " test file(s), " << failedFiles << " failed\n";
    if (options.coverage)
        reportCoverage(coverageFile);
    return failedFiles ? 1 : 0;
}
// flywheel --repl: each input is added to a growing program that is re-run from the start;
// only output produced after the previous inputs is shown. Declarations (functions, classes,
// enums, imports) are kept; statements are kept when they run without error.
bool declaration(const fw::Program &p) {
    return p.body.empty() && (!p.functions.empty() || !p.classes.empty() || !p.enums.empty() ||
                              !p.imports.empty() || !p.components.empty() || !p.families.empty());
}
int repl(const char *argv0) {
    Temp temp;
    auto source = temp.path / "repl.fw", out = temp.path / "out.txt", err = temp.path / "err.txt";
    std::vector<std::string> declarations, statements;
    const std::string sentinel = "\x1f\x1f fw-repl \x1f\x1f";
    std::cout << "Flywheel " FW_VERSION " REPL. Enter statements, expressions, or declarations; "
                 ":quit exits, :reset clears, :show lists the session.\n";
    auto run = [&](const std::vector<std::string> &decls, const std::vector<std::string> &before,
                   const std::string &current, std::string &output, std::string &errors) {
        std::error_code ignored;
        fs::remove(out, ignored);
        fs::remove(err, ignored);
        std::ofstream file(source, std::ios::binary);
        for (auto &d : decls)
            file << d << "\n";
        for (auto &st : before)
            file << st << "\n";
        file << "print \"" << sentinel << "\"\n" << current << "\n";
        file.close();
        auto outPath = out.string(), errPath = err.string();
        std::optional<llvm::StringRef> redirects[] = {std::nullopt, llvm::StringRef(outPath),
                                                      llvm::StringRef(errPath)};
        std::string self = fs::absolute(argv0).string();
        auto status = llvm::sys::ExecuteAndWait(self, {self, "--run", source.string()},
                                                std::nullopt, redirects);
        auto read = [](const fs::path &p) {
            std::ifstream in(p, std::ios::binary);
            std::stringstream text;
            text << in.rdbuf();
            return text.str();
        };
        output = read(out);
        errors = read(err);
#ifdef _WIN32
        // The child's text-mode output ends lines with "\r\n"; std::cout adds the '\r' back.
        for (auto *text : {&output, &errors}) {
            std::string lf;
            for (size_t i = 0; i < text->size(); ++i)
                if (!((*text)[i] == '\r' && i + 1 < text->size() && (*text)[i + 1] == '\n'))
                    lf += (*text)[i];
            *text = std::move(lf);
        }
#endif
        auto at = output.find(sentinel + "\n");
        output = at == std::string::npos ? "" : output.substr(at + sentinel.size() + 1);
        // Report locations relative to the input rather than the generated file.
        auto marker = source.string() + ":";
        for (size_t p; (p = errors.find(marker)) != std::string::npos;)
            errors.replace(p, marker.size(), "input:");
        return status;
    };
    std::string line, chunk;
    while (true) {
        std::cout << (chunk.empty() ? "fw> " : "... ") << std::flush;
        if (!std::getline(std::cin, line))
            break;
        if (chunk.empty()) {
            if (line == ":quit" || line == ":q" || line == ":exit")
                break;
            if (line == ":reset") {
                declarations.clear();
                statements.clear();
                continue;
            }
            if (line == ":show") {
                for (auto &d : declarations)
                    std::cout << d << "\n";
                for (auto &st : statements)
                    std::cout << st << "\n";
                continue;
            }
            if (line.find_first_not_of(" \t") == std::string::npos)
                continue;
        }
        chunk += line + "\n";
        fw::Program parsed;
        try {
            parsed = fw::Parser(fw::lex(chunk)).parse();
        } catch (const fw::Error &e) {
            // An error on the last line usually means the input continues (an open block).
            int lines = static_cast<int>(std::count(chunk.begin(), chunk.end(), '\n'));
            if (e.loc.line >= lines && line.find_first_not_of(" \t") != std::string::npos)
                continue;
            std::cerr << "input:" << e.loc.line << ":" << e.loc.column << ": error: " << e.what()
                      << "\n";
            chunk.clear();
            continue;
        }
        auto input = chunk;
        chunk.clear();
        std::string output, errors;
        if (declaration(parsed)) {
            auto decls = declarations;
            decls.push_back(input);
            run(decls, statements, "", output, errors);
            if (!errors.empty())
                std::cerr << errors;
            else
                declarations.push_back(input);
            continue;
        }
        // A lone expression is printed (unless it has no value, such as a void call).
        int status = -1;
        auto ran = input;
        if (parsed.body.size() == 1 && parsed.body[0]->kind == "expr" && parsed.functions.empty() &&
            parsed.classes.empty()) {
            ran = "print (" + input.substr(0, input.size() - 1) + ")";
            status = run(declarations, statements, ran, output, errors);
            if (status != 0 && errors.find("error:") != std::string::npos && output.empty())
                status = -1;
        }
        if (status == -1) {
            ran = input;
            status = run(declarations, statements, input, output, errors);
        }
        std::cout << output << std::flush;
        std::cerr << errors << std::flush;
        if (status == 0)
            statements.push_back(ran);
    }
    std::cout << "\n";
    return 0;
}
} // namespace
namespace {
// The parsed command line. Every command is a flag: modes say what to do with SOURCE, the
// rest adjust it, and short flags combine (`-dvust`).
struct Cli {
    std::set<std::string> modes;
    bool update = false, version = false, help = false, formatCheck = false;
    std::string output, returnFile;
    std::optional<std::string> source; // -x / --source CODE
    bool lastError = false;            // -E / --error FILE
    std::vector<std::string> positionals, programArguments;
};
int64_t portNumber(const std::string &value) {
    if (value.empty() || value.find_first_not_of("0123456789") != std::string::npos ||
        value.size() > 5 || std::stoi(value) > 65535)
        throw std::runtime_error("--port expects a number in 0..65535");
    return std::stoi(value);
}
// flywheel --format [--check] files...
int formatFiles(const std::vector<std::string> &files, bool check) {
    int status = 0;
    for (auto &file : files) {
        std::ifstream input(file, std::ios::binary);
        if (!input) {
            std::cerr << "flywheel: cannot read " << file << '\n';
            status = 1;
            continue;
        }
        std::ostringstream text;
        text << input.rdbuf();
        try {
            auto formatted = fw::format(text.str());
            if (formatted == text.str())
                continue;
            if (check) {
                std::cout << file << " needs formatting\n";
                status = 1;
            } else {
                std::ofstream out(file, std::ios::binary);
                out << formatted;
            }
        } catch (const fw::Error &e) {
            reportError(e, file);
            status = 1;
        }
    }
    return status;
}
} // namespace
int main(int argc, char **argv) {
    static int anchor;
    auto self = llvm::sys::fs::getMainExecutable(argv[0], &anchor);
    fw::setExecutablePath(self);
    std::string usage =
        "Usage: flywheel [flags] SOURCE [program arguments] [-- program arguments]\n"
        "\n"
        "SOURCE is a .fw/.fly file (the .fw may be left off), a directory with a source.fw, a\n"
        "URL (https, http, ftp, ftps, sftp, ssh, scp, file), or - for standard input. Without a\n"
        "mode, SOURCE is compiled and run. Short flags combine: `flywheel main.fw -dvust`\n"
        "updates Flywheel, prints its version, then runs main.fw in test mode as a desktop app\n"
        "while also serving it.\n"
        "\n"
        "Modes:\n"
        "  -r, --run            compile and run (the default)\n"
        "  -b, --build          write an executable (-o FILE)\n"
        "  -w, --web            build for the browser: FILE.html, .js, .wasm, and .data (the\n"
        "                       program's directory, at /app); needs Emscripten\n"
        "  -j, --jar            build a .jar of Java bytecode that runs anywhere with java -jar\n"
        "                       (with --check, only type-check; with --serve, serve the page)\n"
        "  -n, --native         with --jar: put native code in the jar instead, for this\n"
        "                       operating system and processor only (`flywheel -jn app.fw`)\n"
        "  -c, --check          type-check without running (--emit-ir FILE)\n"
        "  -d, --desktop        show the returned page in a window\n"
        "  -s, --serve          serve the returned page over HTTP (--port N, --host H);\n"
        "                       with --desktop, both at once\n"
        "  -e, --export         write the returned value to OUTPUT (-o OUTPUT, or the next\n"
        "                       argument)\n"
        "  -D, --debug          print the returned value and run time\n"
        "  -t, --test           test mode: run the file's test_* functions first (combines with\n"
        "                       the other modes); alone, tests every test_*.fw and *_test.fw in\n"
        "                       the given files and directories (default .)\n"
        "  -f, --format         format the given files (with -c/--check: only report)\n"
        "      --doc            write HTML documentation of a module (-o FILE)\n"
        "      --repl           interactive session\n"
        "      --lsp            language server\n"
        "      --self-test      run the compiler's test suite\n"
        "  -E, --error SOURCE   print the last error SOURCE stopped with: its message and\n"
        "                       locations, without the source lines\n"
        "\n"
        "Run first, in this order:\n"
        "  -u, --update         reinstall from flywheel.polymorphia.dev\n"
        "  -v, --version        print the version\n"
        "  -h, --help           print this help\n"
        "\n"
        "Options:\n"
        "  -x, --source CODE    run CODE instead of SOURCE\n"
        "  -o, --output FILE    output file (build, export, doc)\n"
        "  -O0..-O3             optimization level\n"
        "  -g                   debug information\n"
        "  --race               detect data races\n"
        "  --hot                reload changed source files while the program runs (at each\n"
        "                       hot.reload(), which Aperture calls every frame)\n"
        "  --coverage           line coverage (test mode)\n"
        "  --port N, --host H   where --serve listens (default 127.0.0.1:8000)\n"
        "  --emit-ir FILE       write the LLVM IR\n";
    if (argc < 2) {
        std::cerr << usage;
        return 2;
    }
    static const std::map<char, std::string> shortModes = {
        {'r', "run"},    {'b', "build"}, {'c', "check"}, {'d', "desktop"}, {'s', "serve"},
        {'e', "export"}, {'D', "debug"}, {'t', "test"},  {'f', "format"},};
    // --built is accepted as a spelling of --build.
    static const std::map<std::string, std::string> longModes = {
        {"--run", "run"},       {"--build", "build"},     {"--built", "build"},
        {"--check", "check"},   {"--desktop", "desktop"}, {"--serve", "serve"},
        {"--export", "export"}, {"--debug", "debug"},     {"--test", "test"},
        {"--format", "format"}, {"--doc", "doc"},         
        {"--repl", "repl"},     {"--lsp", "lsp"},         {"--self-test", "self-test"}};
    Cli cli;
    fw::Options options;
    options.compilerPath = self;
    try {
        for (int i = 1; i < argc; ++i) {
            std::string arg = argv[i];
            auto next = [&](const std::string &flag) -> std::string {
                if (i + 1 >= argc)
                    throw std::runtime_error(flag + " expects a value");
                return argv[++i];
            };
            if (arg == "--") {
                cli.programArguments.assign(argv + i + 1, argv + argc);
                break;
            }
            if (arg.size() < 2 || arg[0] != '-') {
                cli.positionals.push_back(arg); // includes `-`, standard input
                continue;
            }
            if (arg.rfind("--", 0) == 0) {
                auto equals = arg.find('=');
                auto name = arg.substr(0, equals);
                std::optional<std::string> attached;
                if (equals != std::string::npos)
                    attached = arg.substr(equals + 1);
                auto value = [&] { return attached ? *attached : next(name); };
                bool plain = !attached;
                if (auto mode = longModes.find(name); mode != longModes.end() && plain)
                    cli.modes.insert(mode->second);
                else if (name == "--update" && plain)
                    cli.update = true;
                else if (name == "--version" && plain)
                    cli.version = true;
                else if (name == "--help" && plain)
                    cli.help = true;
                else if (name == "--error" && plain)
                    cli.lastError = true;
                else if (name == "--race" && plain)
                    options.race = true;
                else if (name == "--coverage" && plain)
                    options.coverage = true;
                else if (name == "--hot" && plain)
                    hotRequested = true;
                else if (name == "--web" && plain) {
                    options.web = true;
                    cli.modes.insert("build");
                }
                else if (name == "--jar" && plain)
                    jarRequested = true;
                else if (name == "--native" && plain)
                    nativeRequested = true;
                else if (name == "--source")
                    cli.source = value();
                else if (name == "--output")
                    cli.output = value();
                else if (name == "--emit-ir")
                    options.ir = value();
                else if (name == "--return-file")
                    cli.returnFile = value();
                else if (name == "--port")
                    options.servePort = portNumber(value());
                else if (name == "--host")
                    options.serveHost = value();
                else
                    throw std::runtime_error("unknown option " + arg);
                continue;
            }
            // Short flags: -dvust, -O2g, -o FILE or -oFILE, -x CODE.
            for (size_t k = 1; k < arg.size(); ++k) {
                char c = arg[k];
                auto value = [&] {
                    auto rest = arg.substr(k + 1);
                    k = arg.size();
                    return rest.empty() ? next(std::string("-") + c) : rest;
                };
                if (auto mode = shortModes.find(c); mode != shortModes.end())
                    cli.modes.insert(mode->second);
                else if (c == 'u')
                    cli.update = true;
                else if (c == 'v')
                    cli.version = true;
                else if (c == 'h')
                    cli.help = true;
                else if (c == 'w') {
                    options.web = true;
                    cli.modes.insert("build");
                } else if (c == 'j')
                    jarRequested = true;
                else if (c == 'n')
                    nativeRequested = true;
                else if (c == 'g')
                    options.debug = true;
                else if (c == 'E')
                    cli.lastError = true;
                else if (c == 'O') {
                    if (k + 1 >= arg.size() || arg[k + 1] < '0' || arg[k + 1] > '3')
                        throw std::runtime_error("-O expects a level 0..3 (-O2)");
                    options.optimization = arg[++k] - '0';
                } else if (c == 'o')
                    cli.output = value();
                else if (c == 'x')
                    cli.source = value();
                else
                    throw std::runtime_error(std::string("unknown option -") + c +
                                             (arg.size() > 2 ? " in " + arg : ""));
            }
        }
    } catch (const std::exception &e) {
        std::cerr << "flywheel: " << e.what() << " (see flywheel --help)\n";
        return 2;
    }
    bool more =
        !cli.modes.empty() || !cli.positionals.empty() || cli.source || cli.version || cli.help;
    // -u: reinstall, then carry on with the rest of the command line in the new compiler.
    if (cli.update) {
        auto updated = std::getenv("FLYWHEEL_UPDATED");
        if (!updated || !*updated) {
            auto shell = llvm::sys::findProgramByName("sh");
            if (!shell) {
                std::cerr << "flywheel: --update needs sh, curl, and bash\n";
                return 1;
            }
            int status =
                execute(*shell, {"-c", "curl -fsSL https://flywheel.polymorphia.dev/install.sh "
                                       "| bash"});
            if (status != 0 || !more)
                return status;
            setEnvironment("FLYWHEEL_UPDATED", "1");
            // The installed binary may have just been replaced; run whichever is there now.
            return execute(self, std::vector<std::string>(argv + 1, argv + argc));
        }
    }
    if (cli.version)
        std::cout << "Flywheel " FW_VERSION ", LLVM " LLVM_VERSION_STRING "\n" << std::flush;
    if (cli.help)
        std::cout << usage << std::flush;
    if ((cli.version || cli.help || cli.update) && cli.modes.empty() && cli.positionals.empty() &&
        !cli.source)
        return 0;
    if (jarRequested) {
        // --jar builds on its own (-b may be added), and with --check only reports errors. With
        // --serve or --desktop, the jar shows the page.
        for (auto &m : cli.modes)
            if (options.web || (m != "build" && m != "check" && m != "serve" && m != "desktop" && m != "test")) {
                std::cerr << "flywheel: --jar and --" << (options.web ? "web" : m) << " cannot be combined\n";
                return 2;
            }
        if (cli.modes.size() > 1)
            cli.modes.erase("build");
        if (cli.modes.empty() || cli.modes == std::set<std::string>{"test"})
            cli.modes.insert("build");
        auto unsupported = options.race              ? "--race"
                           : options.coverage        ? "--coverage"
                           : hotRequested            ? "--hot"
                           : !cli.returnFile.empty() ? "--return-file"
                           : nativeRequested         ? nullptr
                           : options.debug           ? "-g"
                           : options.optimization    ? "-O"
                                                     : nullptr;
        if (unsupported) {
            std::cerr << "flywheel: " << unsupported << " does not work with --jar"
                      << (options.debug || options.optimization ? " (only with --jar --native)" : "") << '\n';
            return 2;
        }
    } else if (nativeRequested) {
        std::cerr << "flywheel: --native needs --jar (flywheel -jn FILE)\n";
        return 2;
    }
    bool test = cli.modes.erase("test") > 0;
    // -f -c: check formatting rather than type-check.
    if (cli.modes.count("format") && cli.modes.erase("check"))
        cli.formatCheck = true;
    std::string mode = "run";
    if (cli.modes == std::set<std::string>{"desktop", "serve"})
        mode = "desktop+serve";
    else if (cli.modes.size() > 1) {
        std::string names;
        for (auto &m : cli.modes)
            names += (names.empty() ? "--" : " and --") + m;
        std::cerr << "flywheel: " << names << " cannot be combined\n";
        return 2;
    } else if (cli.modes.size() == 1)
        mode = *cli.modes.begin();
    if (cli.lastError) {
        // the record is per source file: `flywheel -E app/` reads app/source.fw's
        if (cli.positionals.size() != 1 || !cli.modes.empty() || cli.source) {
            std::cerr << "usage: flywheel --error SOURCE\n";
            return 2;
        }
        auto file = cli.positionals.front();
        std::error_code ec;
        if (fs::is_directory(file, ec))
            file = (fs::path(file) / "source.fw").string();
        if (fw::diag::showRecord(file))
            return 0;
        std::cerr << "flywheel: no error recorded for " << cli.positionals.front() << '\n';
        return 1;
    }
    if (mode == "self-test") {
        auto python = llvm::sys::findProgramByName("python3");
        if (!python)
            python = llvm::sys::findProgramByName("python");
        if (!python) {
            std::cerr << "Python 3 is required for the development test harness\n";
            return 1;
        }
        return execute(*python, {std::string(FW_TEST_DIR) + "/test_compiler.py", self});
    }
    if (mode == "lsp")
        return fw::languageServer();
    if (mode == "repl")
        return repl(argv[0]);
    if (mode == "doc") {
        auto args = cli.positionals;
        if (!cli.output.empty())
            args.insert(args.end(), {"-o", cli.output});
        return fw::docCommand(args);
    }
    if (mode == "format") {
        if (cli.positionals.empty()) {
            std::cerr << "usage: flywheel --format [--check] files...\n";
            return 2;
        }
        return formatFiles(cli.positionals, cli.formatCheck);
    }
    // The commands became flags; say so rather than failing to find a file named `build`.
    static const std::set<std::string> oldCommands = {
        "run", "build",  "check", "desktop", "serve", "export", "debug",    "test", "format", "fmt",
        "doc", "update", "help",  "version", "repl",  "lsp",    "selftest", "r",      "b",
        "c",   "d",      "s",     "e",       "db",    "t",      "f",        "u",    "h",      "v"};
    if (!cli.source && !cli.positionals.empty()) {
        auto first = cli.positionals.front();
        std::error_code ec;
        if ((first == "get" || first == "add" || first == "install" || first == "pull") &&
            !fs::exists(first, ec)) {
            std::cerr << "flywheel: packages are managed by Pulley: use `pulley pull` (or `ppm pull`)\n";
            return 2;
        }
    }
    if (!cli.source && !cli.positionals.empty() && oldCommands.count(cli.positionals.front())) {
        std::error_code ec;
        if (!fs::exists(cli.positionals.front(), ec)) {
            static const std::map<std::string, std::string> renamed = {
                {"r", "run"},    {"b", "build"},    {"c", "check"},  {"d", "desktop"},
                {"s", "serve"},  {"e", "export"},   {"db", "debug"}, {"t", "test"},
                {"f", "format"}, {"fmt", "format"}, {"u", "update"}, {"h", "help"},
                {"v", "version"}, {"selftest", "self-test"}};
            auto name = cli.positionals.front();
            if (auto it = renamed.find(name); it != renamed.end())
                name = it->second;
            std::cerr << "flywheel: commands are flags now: use `flywheel --" << name
                      << "` (see flywheel --help)\n";
            return 2;
        }
    }
    if (mode == "run" && test && !cli.source)
        return runTests(cli.positionals, options, argv[0]);
    if (!test && options.coverage) {
        std::cerr << "flywheel: --coverage needs --test\n";
        return 2;
    }
    const std::string &command = mode;
    std::string filename, output = cli.output;
    auto &source = cli.source;
    auto programArguments = cli.programArguments;
    try {
        // Positionals: the source file (unless --source), then for export the output file if
        // -o was not given, then program arguments.
        auto &positionals = cli.positionals;
        size_t next = 0;
        if (!source && next < positionals.size())
            filename = positionals[next++];
        // A directory stands for its entry point: `flywheel app/` runs app/source.fw.
        if (!source && !filename.empty() && filename != "-") {
            std::error_code ec;
            if (fs::is_directory(filename, ec)) {
                auto entry = fs::path(filename) / "source.fw";
                if (!fs::is_regular_file(entry, ec)) {
                    std::cerr << "flywheel: " << filename
                              << " is a directory without a source.fw entry point\n";
                    return 2;
                }
                // `flywheel --build app` writes app/app (named after the directory).
                if ((command == "build" || (jarRequested && command != "check")) && output.empty()) {
                    auto dir = fs::absolute(filename).lexically_normal();
                    if (dir.filename().empty())
                        dir = dir.parent_path();
#ifdef _WIN32
                    const char *extension = ".exe";
#else
                    const char *extension = "";
#endif
                    output = (dir / (dir.filename().string() + (jarRequested ? ".jar" : extension))).string();
                }
                filename = entry.string();
            } else if (filename.find("://") == std::string::npos && !fs::exists(filename, ec)) {
                // `flywheel app` runs app.fw when there is no file named `app`.
                auto withExtension = filename + ".fw";
                if (fs::path(filename).extension() != ".fw" &&
                    fs::is_regular_file(withExtension, ec))
                    filename = withExtension;
                else {
                    std::cerr << "flywheel: file '" << filename << "' does not exist\n";
                    return 2;
                }
            }
        }
        if (command == "export" && output.empty() && next < positionals.size())
            output = positionals[next++];
        if (next < positionals.size()) {
            if (command == "build" || command == "check" || jarRequested)
                throw std::runtime_error("unexpected argument: " + positionals[next]);
            programArguments.insert(programArguments.begin(), positionals.begin() + next,
                                    positionals.end());
        }
        if ((filename.empty() && !source) || (command == "export" && output.empty())) {
            std::cerr << usage;
            return 2;
        }
        std::map<std::string, std::string> overlay;
        std::optional<Temp> sourceCopy;
        if (source) {
            filename = "[source].fw";
            sourceFile() = fs::weakly_canonical(fs::absolute(filename)).string();
            sourceText() = *source;
            overlay[sourceFile()] = *source;
            // the program's traceback shows <source> lines from a copy of the code
            sourceCopy.emplace();
            auto copy = sourceCopy->path / "source.fw";
            std::ofstream(copy, std::ios::binary) << *source;
            setEnvironment("FLYWHEEL_SOURCE_FILE", sourceFile());
            setEnvironment("FLYWHEEL_SOURCE_TEXT", copy.string());
        } else if (filename != "-" && filename.find("://") == std::string::npos) {
            // a local file: its last error is kept for `flywheel --error` (a built executable
            // runs without the compiler and keeps nothing)
            errorRecord() = fw::diag::recordPath(filename);
            errorSource() = filename;
            if (!errorRecord().empty()) {
                setEnvironment("FLYWHEEL_ERROR_RECORD", errorRecord());
                setEnvironment("FLYWHEEL_ERROR_SOURCE", fw::diag::absolute(filename));
            }
        }
        auto load = [&] {
            auto program = source ? fw::loadProgram(filename, overlay) : fw::loadProgram(filename);
            if (test)
                addTestRunner(program);
            return program;
        };
        if (source && command == "build" && output.empty())
            output = jarRequested ? "program.jar" : "program";
        bool page = command == "desktop" || command == "serve" || command == "desktop+serve";
        // export and debug run the program and capture its top-level return value; so do run,
        // desktop, and serve with --return-file (the flywheel module uses it).
        bool captures = command == "export" || command == "debug" || !cli.returnFile.empty();
        if (captures && command != "build" && command != "check") {
            if (!page)
                options.entry = "value";
            std::optional<Temp> temp;
            fs::path record = cli.returnFile;
            if (record.empty()) {
                temp.emplace();
                record = temp->path / "return.txt";
            }
            std::error_code ignored;
            fs::remove(record, ignored);
            setEnvironment("FW_RETURN_FILE", record.string());
            double seconds = 0;
            auto runCommand = command == "export" || command == "debug" ? "run" : command;
            int status = compileProgram(runCommand, filename, load, options, "", programArguments,
                                        argv[0], &seconds);
            setEnvironment("FW_RETURN_FILE", "");
            auto value = readReturn(record);
            if (command == "debug") {
                std::cerr << "[debug] ";
                if (value) {
                    auto shown = value->second;
                    if (shown.size() > 120)
                        shown = shown.substr(0, 117) + "...";
                    std::cerr << "returned " << value->first << " " << shown;
                } else
                    std::cerr << "no return value";
                if (status != 0)
                    std::cerr << ", exit status " << status;
                std::cerr << " in " << duration(seconds) << '\n';
            }
            if (command == "export") {
                if (!value) {
                    if (status == 0)
                        std::cerr << "flywheel: " << (source ? "<source>" : filename)
                                  << " returned no value to export\n";
                    return status ? status : 1;
                }
                std::ofstream out(output, std::ios::binary);
                if (auto text = jsonString(value->second))
                    out << *text;
                else
                    out << value->second << '\n';
                if (!out) {
                    std::cerr << "flywheel: cannot write " << output << '\n';
                    return 1;
                }
            }
            return status;
        }
        return compileProgram(command, filename, load, options, output, programArguments, argv[0]);
    } catch (const fw::Error &e) {
        reportError(e, filename);
        return 1;
    } catch (const std::exception &e) {
        std::cerr << "flywheel: error: " << e.what() << '\n';
        return 1;
    }
}
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
namespace {
int executeTied(const std::string &executable, const std::vector<std::string> &args) {
    // The program joins a job that is killed when its last handle (ours) closes. Processes the
    // program starts break away from it, so ones meant to outlive it still do.
    static HANDLE job = [] {
        HANDLE h = CreateJobObjectW(nullptr, nullptr);
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags =
            JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_SILENT_BREAKAWAY_OK;
        if (h && !SetInformationJobObject(h, JobObjectExtendedLimitInformation, &limits,
                                          sizeof limits)) {
            CloseHandle(h);
            h = nullptr;
        }
        return h;
    }();
    std::vector<llvm::StringRef> refs;
    refs.emplace_back(executable);
    for (auto &a : args)
        refs.emplace_back(a);
    std::string error;
    bool failed = false;
    auto started = llvm::sys::ExecuteNoWait(executable, refs, std::nullopt, {}, 0, &error, &failed);
    if (failed) {
        std::cerr << error << '\n';
        return 1;
    }
    if (job)
        AssignProcessToJobObject(job, started.Process);
    auto finished = llvm::sys::Wait(started, std::nullopt, &error);
    if (!error.empty())
        std::cerr << error << '\n';
    return finished.ReturnCode < 0 ? 1 : finished.ReturnCode;
}
} // namespace
#endif
