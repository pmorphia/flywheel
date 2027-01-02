# Flywheel

A C++20 compiler that turns Flywheel source into LLVM IR, native object files, and executables. Native markup and components become compiled element construction with escaped HTML serialization. Programs require neither Python nor a runtime interpreter.

Flywheel is currently in its **beta** phase: version **2.43 (beta-43)** (`flywheel --version`).

## Why Flywheel

- **Readable like a script, ships like C++.** Code reads with `print`, `match`, `when`, and blocks closed by `end` or written in `{ }`, and compiles through LLVM to a standalone native executable. You don't need an interpreter or a runtime to install.
- **Markup is part of the language.** `<ul>{items.map(...)}</ul>` is a typed expression with escaped HTML serialization. The same file can be printed, exported, served over HTTP (`--serve`), or shown in a native desktop window (`--desktop`).
- **The compiler catches more mistakes.** Units of measure (`100m + 10s` is a compile error), nullable types with narrowing, exhaustive `match`, and monomorphized generics are all checked when you compile.
- **Memory is freed predictably.** Reference counting frees values as soon as they're unused, a cycle collector cleans up cycles, and games can choose when collection runs (`gc.step`, `gc.pause`).
- **You can call other languages directly.** `import c`, `import++`, `import objc`, `import rust`, `import zig`, `import swift`, `import fortran`, and `import go` compile the source file and let you call its functions, and `import js` does the same with JavaScript in the browser. Native panics and exceptions become catchable errors.
- **The tooling ships with the compiler.** One `flywheel` binary includes the test runner with coverage, the formatter, the doc generator, the REPL, the language server, a race detector, and colored tracebacks. Packages come from [Pulley](../pulley/README.md).

## Build

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DLLVM_DIR="$(llvm-config --cmakedir)"
cmake --build build --parallel 2
ctest --test-dir build --output-on-failure
```

### Dependencies

| | Linux | macOS | Windows |
|---|---|---|---|
| Build | CMake 3.24+, C++20 compiler, LLVM 21–23 dev libraries | Same, with the Xcode Command Line Tools and LLVM from Homebrew (`-DLLVM_DIR="$(brew --prefix llvm)/lib/cmake/llvm"`) | Same, from an x64 Visual Studio developer shell with an MSVC build of LLVM |
| `flywheel --build` | System linker and C++ runtime (mold/lld used if found); running a program needs none | System linker (Xcode Command Line Tools) | MSVC linker |
| `flywheel --jar` (optional) | A JDK 17 or newer when Flywheel is built (`JAVA_HOME` or `PATH`) | Same | Same |
| Desktop windows (optional) | GTK + WebKitGTK dev packages, e.g. `libgtk-3-dev libwebkit2gtk-4.1-dev` | Downloaded at build time; uses the system WKWebView | Downloaded at build time; users need the WebView2 runtime |

SQLite 3.54.1 and Mbed TLS 4.1.1 (HTTPS) are compiled into the runtime, so programs need no system SQLite or OpenSSL. Configuring downloads them once from pinned, hash-checked releases; for an offline build, set `FETCHCONTENT_SOURCE_DIR_SQLITE` and `FETCHCONTENT_SOURCE_DIR_MBEDTLS` to extracted copies. The HTTPS client trusts the system's root certificates (the Windows store, `/etc/ssl/cert.pem` on macOS, or the distribution's CA bundle on Linux). Python 3 is optional and only runs the test suite. See [desktop windows](docs/desktop.md) for backend options.

## Use

```sh
build/flywheel examples/hello.fly            # compile and run (also `fw SOURCE`; a directory runs its source.fw)
build/flywheel app.fw arguments -- --more    # program arguments; those starting with - go after --
build/flywheel --build examples/core.fly -O3 -o core
build/flywheel --check examples/demo.fly --emit-ir demo.ll
build/flywheel --desktop my_app.fw           # show the element the file returns in a window
build/flywheel --serve my_app.fw --port 8080 # serve it at http://127.0.0.1:8080/
build/flywheel --export report.fw report.html # write the value the file returns
build/flywheel --debug app.fw                # print the returned value and run time
build/flywheel -x 'print 6 * 7'              # run code given on the command line
build/flywheel https://example.com/hello.fw  # or ssh://, sftp://, file://, ...
build/flywheel --jar app.fw                  # app.jar, for java -jar; -jn puts native code in it
build/flywheel --build -g app.fw -o app      # DWARF lines and locals for gdb/lldb
build/flywheel --race app.fw                 # stop on data races between threads
build/flywheel --test --coverage             # run test_*.fw / *_test.fw files, report lines
build/flywheel --format --check src/*.fw     # indentation formatter
build/flywheel --doc lib.fw -o lib.html      # HTML from documentation comments
build/flywheel --repl                        # interactive session
build/flywheel --lsp                         # language server for editors
build/flywheel main.fw -dvust                # update, print the version, then test, show, and serve main.fw
```

Every command is a flag, and short flags combine (`-dvust` is `-d -v -u -s -t`). Running compiles and executes the program, returning its exit status; a top-level `return 3` ends the program with status 3. `--desktop` and `--serve` (alone or together) run a program whose top level returns an element or fragment, and show it in a native window or serve it over HTTP ([details](docs/tooling.md#pages-desktop-and-serve)). `--export` writes the value a program returns at top level (any value: text, markup, or JSON) to a file, and `--debug` prints it with the run time. Source files can be URLs (`https`, `http`, `ftp`, `ftps`, `sftp`, `ssh`, `scp`, `file`), and `-x CODE` runs code instead of a file. `--check` runs the front end and verifies generated LLVM IR without linking. `--web` (`-w`) builds a program for the browser (WebAssembly through Emscripten, with a page to open it in; [details](docs/web.md)), Aperture games included. `--jar` (`-j`) compiles a program to Java bytecode in a `.jar` that runs anywhere with `java -jar`, and can use Java classes; `--jar --native` (`-jn`) puts native code in the jar instead ([details](docs/tooling.md#jars)). Optimization levels `-O0` through `-O3` are accepted. Uncaught errors print a colored traceback with the source line and failing columns of every call, and `flywheel --error FILE` (`-E`) prints the last error a file stopped with again ([details](docs/tooling.md#errors-and-tracebacks)). `flywheel --self-test` runs the compiler's own regression suite. See [tooling](docs/tooling.md).

## A tour

```flywheel
import html.*

interface Shape
    function area() returns double
end

class Circle implements Shape
    double radius
    function area() returns double
        return 3.14159 * this.radius * this.radius
    end
end

class Square implements Shape
    double side
    constructor(double side)
        this.side = side
    end
    function area() returns double
        return this.side * this.side
    end
end

enum Size
    Small, Large
end

function size(Shape shape) returns Size
    match shape
        case Circle c if c.radius > 2.0 do
            return Size.Large
        case Square s if s.side > 3.0 do
            return Size.Large
        else do
            return Size.Small
    end
end

class Box<T>
    T value
end

Shape[] shapes = [Circle(1.0), Square(4.0)]
for shape in shapes do
    print shape.area(), size(shape)
end

int? best = null
print best otherwise 0, "héllo".length, 7.5 // 2, 1 < 2 < 3
print Box("generic").value
print <ul>{shapes.map(function(Shape s) => <li>{s.area()}</li>)}</ul>
```

The language has classes with `constructor` and `destructor`, `public`/`private`/`protected`, `static` and `readonly` members, and operator methods; `struct` value types (points, colors, rectangles) that are copied like numbers and never allocated; multiple inheritance (C3 method order, `super.method` and `super.Base.method`), interfaces, function and class decorators, the conditional expression `x if c else y`, `unless`, `spawn` for threads, enums (including enums with data), exhaustive `match` statements and expressions with destructuring, monomorphized generics with constraints and generic methods, nullable values (including `int?`) with `otherwise` fallbacks and null-check narrowing, `char`, closures that share captured variables, first-class methods and constructors, sets and custom map keys, frozen collections, `defer`, format specs in interpolation, and an iterator protocol. See [language decisions](docs/language.md), [types](docs/types.md), and [collections](docs/collections.md).

```flywheel
enum Token
    Number(int value)
    Name(string text)
    Plus
end

function describe(Token t) returns string
    return match t
        case Token.Number(n) if n < 0 => "negative {n}"
        case Token.Number(n) => "number {n:,}"
        case Token.Name(text) => "name " + text
        case Token.Plus => "plus"
    end
end

var (label, count) = ["tokens", 3]
print describe(Token.Number(1500)), "{label}: {count:>4}"
```

## Vectors, slices, and named arguments

`vector2`, `vector3`, and `vector4` are built in: positions and directions in `double`s with compass and axis moves (`up`/`north`, `east`, `forward`, `ana`, `movex(n)`, ...), written `vector3(1, 2, 3)`, `vector3(x=1, y=2, z=3)`, `<vector3 x=1 y=2 z=3>`, or `<vector3 1 2.5 3>`. `a..b` between two vectors is a tuple of every cell from one to the other (as `1..3` is `(1, 2, 3)`); `a:b` between two integers is a `slice`, which also picks parts of strings and arrays (`text[:5]`, `xs[-2:]`, `xs[::-1]`). Arguments can be passed by name, and `x .= f()` (`x = x.f()`), `x++`, `x--`, and `**` round out the operators. See [built-in vectors](docs/types.md#built-in-vectors), [slices](docs/collections.md#slices), and [assignment](docs/language.md#assignment).

```flywheel
var player = <vector2 x=0 y=0>
player .= north(2)
player.x++
print player, <vector2 x=0 y=0>..<vector2 x=1 y=1>
# <vector2 x=1 y=2> (<vector2 x=0 y=0>, <vector2 x=0 y=1>, <vector2 x=1 y=1>)

print "hello world"[::-1], [1, 2, 3, 4][1:3], 2 ** 10     # dlrow olleh [2, 3] 1024
function banner(string text, string fill = "-", int width = 20) returns string
    var side = fill * ((width - text.length) // 2)
    return side + text + side
end
print banner("hi", width=8), banner(fill="=", text="ok", width=6)     # ---hi--- ==ok==
```

Imports navigate directories: `import .rules` (next to this file), `import ..shared.util` (one directory up), `import @lib.ui` (from the project root), `import ui.{button, slider as s}` (several at once), and a directory with a main module is itself a module. See [navigating directories](docs/modules.md#navigating-directories).

## Reactive variables and units

`reactive` variables can be watched: `when condition do ... end` runs each time the condition becomes true and its `else do` body each time it becomes false again (a plain variable the condition reads becomes reactive, and fields and the functions it calls are followed too; `when condition run call()` runs one call, as `if`, `else`, `while`, and `for` can too; `defer when` checks between statements instead of during assignments), and `computed` values follow their expression. `bool alive/dead = true` declares a bool with a negated alias. Units of measure are checked at compile time and apply to every numeric type: `unitns`, `unit`, and `unitconv` declare dimensions, units, and relations, the `metric`, `imperial`, and `time` modules declare common ones, and `100m + 2km`, `distance in cm`, and `100m / 10s` work while `100m + 10s` is a compile error. `time.sleep` takes seconds or a time quantity (`time.sleep 500ms`). See [reactive variables](docs/reactive.md) and [units](docs/units.md).

```flywheel
reactive bool playerAlive/playerDead = true
when playerDead do
    print "Game over!"
end
playerAlive = false              # prints "Game over!"

import metric
import time
int[time] duration = 90s
print duration in time.min       # 1.5min
print 12.5km / 30min in kmph     # 25kmph
```

## Constructors

A bare class name is the class itself; calling it constructs:

```flywheel
import desktop
var Window = desktop.window             # the class
var main = desktop.window()             # a window with defaults
var named = desktop.window "my-window"  # outer call without parentheses
var same = desktop.window("my-window")
```

## Native code

`import c name`, `import cxx name` (or `import++ name`), and likewise `objc`, `rust`, `zig`, `swift`, `fortran`, and `go` compile a source file of that language and call its functions directly; C++ exceptions, Rust and Go panics, and Swift errors become catchable `NativeError`s. In [`--web`](docs/web.md#javascript) builds, `import js name` calls the functions of a JavaScript module and waits for its promises. C and C++ pointers cross as `int` handles, and `// flywheel: pkg sdl3` or `// flywheel: link m` comments in the source name the libraries it needs. See [native imports](docs/modules.md#native-imports).

```flywheel
import rust fast          # fast.rs: pub fn fib(n: u64) -> u64 { ... }
import++ "text.cpp" as text
print fast.fib(30), text.reverse("flywheel")
```

## Libraries

Native modules cover strings, math, files and paths, regular expressions, time and dates, JSON (indexing, encoding any value, typed decoding into nested classes, files, and `<json>` literals), running other Flywheel files (`flywheel.run`), terminal and file streams, child processes with captured output, timeouts, pipes, environment and working directory, TCP sockets, threads with channels and mutexes, cycle collection, HTTP/HTTPS servers with keep-alive, chunked uploads, and optional handler worker threads, an HTTP/HTTPS client, hashing and HMAC, secure random numbers, base64/hex/URL encodings, UUIDs, gzip/zlib/zip compression, SQLite databases, TOML and YAML parsing, HTML parsing, and desktop windows with event handlers, JavaScript bindings, live updates, and multiple windows. Library modules written in Flywheel add CSV, URLs, logging, command-line arguments, big integers, exact decimals, and random choices, shuffles, and samples. See the [library reference](stdlib/README.md), [input and processes](docs/input-processes.md), [concurrency](docs/concurrency.md), and [desktop windows](docs/desktop.md).

```flywheel
import html.*
import web
function index() returns element
    return <html><body><h1>Hello</h1></body></html>
end
print web.serve("/", index, 8000, "0.0.0.0")
```

Markup tags come from `import html.*`, `import svg.*`, or declared [element families](docs/html-dom.md#element-families), and trees support CSS selectors (including pseudo-classes and sibling combinators), parent links, `closest`, and DOM-style mutation. See [HTML tools](docs/html-dom.md).

## Games

[Aperture](aperture/README.md) (`pulley pull aperture`) is the 2D and 3D game library: a window, input, batched sprites and shapes, text, cameras, meshes with lighting, render targets, shaders, and sound, on SDL3 and OpenGL.

```flywheel
import aperture as ap

ap.open("Hello", 800, 450)
var position = ap.center()
while ap.frame() do
    position = position + ap.steer() * (240 * ap.delta())
    ap.clear(ap.NAVY)
    ap.circle(position.x, position.y, 24, ap.ORANGE)
end
ap.close()
```

Game math is built in: `vector2`, `vector3`, and `vector4` (`<vector3 0 1 0>`) need no import and carry `normalized`, `lerp`, `cross`, and the rest, and `import vecmath.*` adds `mat4` and `quat` over them; Aperture uses the same types. Arrays of structs and numbers are stored as one contiguous block, so updating tens of thousands of particles a frame allocates nothing, and C libraries take those arrays, structs by value, and Flywheel functions as callbacks directly (see [native imports](docs/modules.md#structs-arrays-and-callbacks)). `flywheel --new --game NAME` starts a game project.

For animated pages rather than games, desktop windows call `window.on_frame(function(double elapsed) ...)` once per display frame and change the page in place; see [desktop windows](docs/desktop.md#animation).

## Memory

Values are reference counted (atomically only while other threads run) and freed deterministically; a synchronous cycle collector reclaims unreachable cycles, and `weak<T>` is available for back links. `gc.step(seconds)`, `gc.pause()`, and `gc.resume()` let games and other real-time programs decide when collection happens. See [runtime ownership](docs/runtime.md).

## Modules and errors

Local `.fw` / `.fly` imports resolve first, then installed packages (`.flywheel-modules`, then the installation's `modules` directory), then library and native modules. Packages are installed by [Pulley](../pulley/README.md) (`pulley` / `ppm`) from Distrobase registries; the `flywheel` command has no package commands. Top-level declarations are public by default; `private` hides implementation names. Dependency initialization runs once, and import cycles and wildcard collisions are diagnosed. See [modules](docs/modules.md). Typed `try`/`catch`/`finally`, declared error types (`error HttpFailure(int status)`, `throw HttpFailure(503) with "down"`), errors named by strings (`throw "Name" with "message"`, `catch "Name" e`, with a warning when nothing throws the name), `assert condition "message"`, `Result<T,E>`, and typed library errors are described in [error handling](docs/errors.md). Imports also take strings, file paths, and URLs: `import "https://example.com/lib.fw"`. `extend module.Class` at the top of a file makes a class's public members names of the file.

## Development and measurements

The black-box regression suite builds independent executables at `-O0` and `-O3`, compares their output, checks compile diagnostics and runtime traps, and exercises live HTTP/HTTPS servers, processes, sockets, threads, the formatter, the test runner, and the language server. For runtime ownership checks with Clang and its sanitizer runtimes installed:

```sh
python3 tests/sanitizers.py build/flywheel
```

[Benchmarks](benchmarks/README.md) compare equivalent observable workloads with C++ and CPython; there is no general speed advantage claim.

An optional local install is supported:

```sh
cmake --install build --prefix "$PWD/install"
install/bin/flywheel examples/hello.fly
```

The installed compiler locates its runtime archive in `../lib`; the C++ linker toolchain and LLVM shared libraries must remain available.

## VS Code

The [Flywheel VS Code extension](https://github.com/pmorphia/vscode-flywheel) supplies syntax highlighting and snippets for `.fw` / `.fly` files, and starts `flywheel --lsp` for diagnostics, hover, go to definition, references, rename, context-aware completion (members by type, modules and files, tags, auto-imports, and whole-line templates such as `__page__` and `__window__`), document symbols, formatting, and optional ghost parentheses on calls written without them (set `flywheel.path` if the compiler is not on `PATH`). Other editors can use `flywheel --lsp` through a generic LSP client.
