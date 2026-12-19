package flywheel.runtime;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.URISyntaxException;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.concurrent.TimeUnit;

/** The environment, child processes, and the program's own arguments and place. */
public final class Os {
    private Os() {}
    private static List<String> arguments = new ArrayList<>();
    /** Variables the compiler sets for the program it runs; its children do not inherit them. */
    private static final List<String> PRIVATE = List.of("FW_RETURN_FILE", "FLYWHEEL_ERROR_RECORD",
        "FLYWHEEL_ERROR_SOURCE", "FLYWHEEL_SOURCE_FILE", "FLYWHEEL_SOURCE_TEXT");

    public static void fw_set_args(long count, Object values) {
        arguments = new ArrayList<>();
        if (values instanceof String[] all)
            for (int i = 1; i < all.length; i++) // after the program's name
                arguments.add(Text.bytes(all[i]));
    }
    public static Obj fw_os_args(Frame f) {
        return Strings.array(f, arguments);
    }
    /** __os__ (0) and __arch__ (1): what the jar runs on. */
    public static Obj fw_platform(Frame f, long which) {
        String name = System.getProperty(which == 0 ? "os.name" : "os.arch").toLowerCase(java.util.Locale.ROOT);
        if (which == 0)
            return Core.string(f, name.startsWith("windows") ? "windows" : name.startsWith("mac") ? "macos" :
                                  name.startsWith("linux") ? "linux" : "unix");
        switch (name) {
        case "amd64":
        case "x86_64":
            return Core.string(f, "x86_64");
        case "aarch64":
        case "arm64":
            return Core.string(f, "arm64");
        case "x86":
        case "i386":
        case "i686":
            return Core.string(f, "x86");
        case "arm":
        case "riscv64":
            return Core.string(f, name);
        default:
            return Core.string(f, "unknown");
        }
    }
    static String secret(String name) {
        String v = System.getenv(name);
        return v == null ? "" : Text.bytes(v);
    }
    public static Obj fw_env(Frame f, Object name) throws Fail {
        String key = Text.unicode(Core.text(name));
        return Core.string(f, PRIVATE.contains(key) ? "" : secret(key));
    }
    public static double fw_clock() {
        return System.nanoTime() * 1e-9;
    }
    public static void fw_sleep(double seconds) throws Fail {
        if (!(seconds >= 0) || Double.isInfinite(seconds))
            throw new Fail("invalid sleep duration", "NumericError");
        long nanos = (long) (seconds * 1e9);
        try {
            Thread.sleep(nanos / 1000000, (int) (nanos % 1000000));
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
        }
    }
    public static void fw_os_exit(long code) {
        Out.flush();
        System.err.flush();
        System.exit((int) code);
    }
    public static long fw_os_pid() {
        return ProcessHandle.current().pid();
    }
    /** The jar the program runs from. */
    private static Path jar() {
        try {
            var source = Os.class.getProtectionDomain().getCodeSource();
            return Path.of(source.getLocation().toURI()).toRealPath();
        } catch (IOException | URISyntaxException | RuntimeException e) {
            return Path.of("program.jar").toAbsolutePath();
        }
    }
    /**
     * __file__ (which 0) and __dir__ (which 1). `relative` is the source file's path relative to
     * the main file's directory ("" for the main file), so modules keep their place around the jar.
     */
    public static Obj fw_program_location(Frame f, long which, String relative, long length) throws Fail {
        String jar = Files.text(jar()), directory = Files.parent(jar);
        if (length == 0)
            return Core.string(f, which != 0 ? directory : jar);
        String file = Files.join(directory, relative);
        return Core.string(f, which != 0 ? Files.parent(file) : file);
    }

    // Processes -----------------------------------------------------------------------------------
    private static final class Request {
        List<List<String>> stages = new ArrayList<>();
        String cwd = "", input = "";
        Map<String, String> env = new HashMap<>();
        boolean inherit = true, capture = true;
        double timeout;
    }
    private static final class Outcome {
        long status;
        String out = "", err = "";
        boolean timedOut;
    }
    private static void argument(String s) {
        if (s.indexOf('\0') >= 0)
            throw new Fail("process arguments cannot contain NUL bytes", "ProcessError");
    }
    /**
     * Windows programs split one command line, where a quote inside an argument needs a backslash,
     * and so does each backslash before it. Java leaves that to its caller.
     */
    private static String quoted(String s) {
        if (!Files.WINDOWS || s.indexOf('"') < 0)
            return s;
        var out = new StringBuilder("\"");
        int slashes = 0;
        for (char c : s.toCharArray()) {
            if (c == '"')
                out.append("\\".repeat(slashes + 1));
            slashes = c == '\\' ? slashes + 1 : 0;
            out.append(c);
        }
        return out.append("\\".repeat(slashes)).append('"').toString();
    }
    private static ProcessBuilder builder(Request r, List<String> stage) {
        if (stage.isEmpty() || stage.get(0).isEmpty())
            throw new Fail("each process needs a nonempty command", "ProcessError");
        var command = new ArrayList<String>();
        for (String s : stage) {
            argument(s);
            command.add(quoted(Text.unicode(s)));
        }
        var b = new ProcessBuilder(command);
        var env = b.environment();
        if (!r.inherit)
            env.clear();
        env.keySet().removeAll(PRIVATE);
        r.env.forEach((name, value) -> {
            argument(name);
            argument(value);
            if (name.isEmpty() || name.indexOf('=') >= 0)
                throw new Fail("invalid environment variable name '" + name + "'", "ProcessError");
            env.put(Text.unicode(name), Text.unicode(value));
        });
        if (!r.cwd.isEmpty()) {
            argument(r.cwd);
            b.directory(new File(Text.unicode(r.cwd)));
        }
        return b;
    }
    private static Fail start(String command, IOException e) {
        String text = String.valueOf(e.getMessage());
        String[][] known = {{"error=2,", "No such file or directory"}, {"error: 2 ", "No such file or directory"},
            {"error=13", "Permission denied"}, {"error: 13", "Permission denied"}, {"error=8,", "Exec format error"}};
        String why = text.substring(text.indexOf(", ") + 1).trim();
        for (String[] k : known)
            if (text.contains(k[0]))
                why = k[1];
        return new Fail("cannot start process '" + command + "': " + Text.bytes(why), "ProcessError");
    }
    /** Java reports a child ended by a signal as 128 + its number; Flywheel as the number negated. */
    private static long status(int code) {
        return !Files.WINDOWS && code > 128 && code < 160 ? 128 - code : code;
    }
    private static long waitFor(Process p) {
        for (;;)
            try {
                return p.waitFor();
            } catch (InterruptedException e) {
                p.destroy();
                throw new Fail("cannot wait for process: interrupted", "ProcessError");
            }
    }
    private static long run(List<String> command) {
        Out.flush();
        var b = builder(new Request(), command).inheritIO();
        try {
            return waitFor(b.start());
        } catch (IOException e) {
            throw start(command.get(0), e);
        }
    }
    public static long fw_shell(Object command) throws Fail {
        String text = Core.text(command);
        argument(text);
        return run(Files.WINDOWS ? List.of("cmd.exe", "/d", "/s", "/c", text) : List.of("/bin/sh", "-c", text));
    }
    private static List<String> strings(Object array) {
        var out = new ArrayList<String>();
        if (array != null)
            for (Slot s : Core.items(array))
                out.add(s.o instanceof Obj ? ((Obj) s.o).text : "");
        return out;
    }
    public static long fw_command(Object command) throws Fail {
        var arguments = strings(command);
        if (arguments.isEmpty())
            throw new Fail("os.command requires a nonempty argument array", "ProcessError");
        if (arguments.get(0).isEmpty())
            throw new Fail("os.command requires a nonempty executable name", "ProcessError");
        return status((int) run(arguments));
    }
    private static final class Reader extends Thread {
        final InputStream in;
        final ByteArrayOutputStream bytes = new ByteArrayOutputStream();
        Reader(InputStream in) {
            super(null, null, "flywheel-process-output", 1 << 18);
            this.in = in;
            setDaemon(true);
            start();
        }
        @Override public void run() {
            try {
                in.transferTo(bytes);
            } catch (IOException e) {
                // the process ended
            }
        }
        String text() {
            try {
                join();
            } catch (InterruptedException e) {
                interrupt();
            }
            return Text.of(bytes.toByteArray());
        }
    }
    private static Outcome run(Request r) {
        Out.flush();
        boolean feed = r.capture || !r.input.isEmpty();
        var builders = new ArrayList<ProcessBuilder>();
        for (int i = 0; i < r.stages.size(); ++i) {
            var b = builder(r, r.stages.get(i));
            if (i == 0 && !feed)
                b.redirectInput(ProcessBuilder.Redirect.INHERIT);
            if (!r.capture) {
                b.redirectError(ProcessBuilder.Redirect.INHERIT);
                if (i + 1 == r.stages.size())
                    b.redirectOutput(ProcessBuilder.Redirect.INHERIT);
            }
            builders.add(b);
        }
        List<Process> all;
        try {
            all = builders.size() == 1 ? List.of(builders.get(0).start()) : ProcessBuilder.startPipeline(builders);
        } catch (IOException e) {
            String name = r.stages.get(0).get(0);
            for (var stage : r.stages)
                if (String.valueOf(e.getMessage()).contains("\"" + Text.unicode(stage.get(0)) + "\""))
                    name = stage.get(0);
            throw start(name, e);
        }
        Process last = all.get(all.size() - 1);
        Reader out = null;
        var errors = new ArrayList<Reader>();
        if (r.capture) {
            out = new Reader(last.getInputStream());
            for (Process p : all)
                errors.add(new Reader(p.getErrorStream()));
        }
        if (feed) {
            Thread writer = new Thread(null, () -> {
                try (OutputStream in = all.get(0).getOutputStream()) {
                    in.write(Text.raw(r.input));
                } catch (IOException e) {
                    // the process does not read all of its input
                }
            }, "flywheel-process-input", 1 << 18);
            writer.setDaemon(true);
            writer.start();
        }
        var outcome = new Outcome();
        if (r.timeout > 0) {
            long deadline = System.nanoTime() + (long) (r.timeout * 1e9);
            try {
                for (Process p : all)
                    if (!p.waitFor(Math.max(0, deadline - System.nanoTime()), TimeUnit.NANOSECONDS))
                        outcome.timedOut = true;
            } catch (InterruptedException e) {
                outcome.timedOut = true;
            }
            if (outcome.timedOut)
                for (Process p : all) {
                    p.descendants().forEach(ProcessHandle::destroyForcibly);
                    p.destroyForcibly();
                }
        }
        outcome.status = status((int) waitFor(last));
        if (outcome.timedOut && Files.WINDOWS)
            outcome.status = 1;
        if (out != null) {
            outcome.out = out.text();
            StringBuilder err = new StringBuilder();
            for (Reader e : errors)
                err.append(e.text());
            outcome.err = err.toString();
        }
        return outcome;
    }
    /** os.process fields: command, cwd, env, inherit_env, input, timeout, capture. */
    private static Request request(Object process) {
        Node p = Core.node(process);
        var r = new Request();
        var stage = strings(p.slots.ref(0));
        if (stage.isEmpty())
            throw new Fail("os.process requires a nonempty command array", "ProcessError");
        r.stages.add(stage);
        r.cwd = p.fieldText(1);
        if (p.slots.ref(2) instanceof Table) {
            Table env = (Table) p.slots.ref(2);
            synchronized (env) {
                for (int i = 0; i < env.keys.size; ++i)
                    r.env.put(((Obj) env.keys.ref(i)).text, env.fieldText(i));
            }
        }
        r.inherit = p.slots.number(3) != 0;
        r.input = p.fieldText(4);
        r.timeout = Double.longBitsToDouble(p.slots.number(5));
        r.capture = p.slots.number(6) != 0;
        return r;
    }
    private static Obj result(Frame f, Outcome o) {
        Node out = Core.instance(f, "os.result", "status,stdout,stderr,timed_out");
        out.slots.add(Slot.of(o.status));
        out.slots.add(Slot.of(Core.string(f, o.out)));
        out.slots.add(Slot.of(Core.string(f, o.err)));
        out.slots.add(Slot.of(o.timedOut));
        return out;
    }
    public static Obj fw_os_run(Frame f, Object process) throws Fail {
        return result(f, run(request(process)));
    }
    public static Obj fw_os_pipeline(Frame f, Object commands, Object input) throws Fail {
        var r = new Request();
        for (Slot s : Core.items(commands))
            r.stages.add(strings(s.o));
        if (r.stages.isEmpty())
            throw new Fail("os.pipeline requires at least one command", "ProcessError");
        r.input = Core.text(input);
        return result(f, run(r));
    }

    // Background processes: os.start returns at once with the child's process ID.
    private static final Map<Long, Process> started = new HashMap<>();

    private static long start(Request r, String log) {
        if (r.stages.get(0).isEmpty() || r.stages.get(0).get(0).isEmpty())
            throw new Fail("os.start needs a nonempty command", "ProcessError");
        Out.flush();
        var b = builder(r, r.stages.get(0));
        b.redirectInput(new File(Files.WINDOWS ? "NUL" : "/dev/null"));
        if (log.isEmpty())
            b.redirectOutput(ProcessBuilder.Redirect.INHERIT).redirectError(ProcessBuilder.Redirect.INHERIT);
        else {
            File target = Files.path(log).toFile();
            try {
                Files.write(log, "", java.nio.file.StandardOpenOption.CREATE, java.nio.file.StandardOpenOption.APPEND);
            } catch (IOException e) {
                throw new Fail("cannot open log file '" + log + "': " + Files.why(e), "FileError");
            }
            b.redirectOutput(ProcessBuilder.Redirect.appendTo(target)).redirectErrorStream(true);
        }
        try {
            Process p = b.start();
            synchronized (started) {
                started.put(p.pid(), p);
            }
            return p.pid();
        } catch (IOException e) {
            throw start(r.stages.get(0).get(0), e);
        }
    }
    private static Process child(long pid) {
        synchronized (started) {
            Process p = started.get(pid);
            if (p == null)
                throw new Fail(Files.WINDOWS ? "process " + pid + " was not started by os.start"
                                             : "process " + pid + " is not a child of this program", "ProcessError");
            return p;
        }
    }
    public static long fw_os_start(Object process, Object log) throws Fail {
        return start(request(process), Core.text(log));
    }
    public static long fw_os_start_command(Object command, Object log) throws Fail {
        var r = new Request();
        r.stages.add(strings(command));
        if (r.stages.get(0).isEmpty())
            throw new Fail("os.start needs a nonempty command array", "ProcessError");
        return start(r, Core.text(log));
    }
    public static long fw_os_alive(long pid) throws Fail {
        return child(pid).isAlive() ? 1 : 0;
    }
    public static long fw_os_wait(long pid) throws Fail {
        return status((int) waitFor(child(pid)));
    }
    private static boolean signal(long target, long signal) {
        try {
            var b = new ProcessBuilder("/bin/sh", "-c", "kill -s " + signal + " -- " + target);
            b.redirectErrorStream(true).redirectOutput(ProcessBuilder.Redirect.DISCARD);
            return waitFor(b.start()) == 0;
        } catch (IOException e) {
            return false;
        }
    }
    public static long fw_os_kill(long pid, long signal) throws Fail {
        if (Files.WINDOWS) {
            Process p;
            synchronized (started) {
                p = started.get(pid);
            }
            return p != null && p.isAlive() && p.toHandle().destroyForcibly() ? 1 : 0;
        }
        if (pid <= 0)
            throw new Fail("os.kill needs a process ID above 0", "ProcessError");
        // The process group it leads, if it made one (as shells and daemons do), else the process.
        return signal(-pid, signal) || signal(pid, signal) ? 1 : 0;
    }

    // The flywheel module -------------------------------------------------------------------------
    /** A top-level `return` records its value (as "type\njson") when FW_RETURN_FILE is set. */
    public static void fw_return_record(Frame f, Object box, String type) throws Fail {
        String path = secret("FW_RETURN_FILE");
        if (path.isEmpty())
            return;
        try {
            Files.write(path, Text.sourceType(type) + "\n" + (box == null ? "" : Data.encode(Core.boxed(box), 0)));
        } catch (IOException e) {
            throw new Fail("cannot write the return value to " + path, "FileError");
        }
    }
    /** flywheel.run and the like: runs the compiler on a file and returns its top-level value. */
    public static Obj fw_flywheel_invoke(Frame f, String compiled, Object command, Object file, Object options,
                                         Object args) throws Fail {
        String chosen = secret("FLYWHEEL_COMPILER");
        String compiler = !chosen.isEmpty() ? chosen
            : !compiled.isEmpty() && java.nio.file.Files.exists(Files.path(compiled)) ? compiled : "flywheel";
        Path record = null;
        try {
            record = java.nio.file.Files.createTempFile("flywheel-return-", ".txt");
            java.nio.file.Files.delete(record);
            var argv = new ArrayList<>(Arrays.asList(compiler, "--" + Core.text(command)));
            argv.addAll(strings(options));
            argv.addAll(List.of(Core.text(file), "--return-file", Files.text(record)));
            var items = strings(args);
            if (!items.isEmpty()) {
                argv.add("--");
                argv.addAll(items);
            }
            long status = status((int) run(argv));
            String recorded = java.nio.file.Files.exists(record) ? Files.read(Files.text(record)) : "";
            java.nio.file.Files.deleteIfExists(record);
            int line = recorded.indexOf('\n');
            if (line < 0) {
                if (status != 0)
                    throw new Fail("flywheel --" + Core.text(command) + " " + Core.text(file) +
                                   " failed with status " + status, "ProcessError");
                return Data.json(f, new Json(Json.NULL, "null"));
            }
            return Data.json(f, Json.parse(recorded.substring(line + 1)));
        } catch (IOException e) {
            throw new Fail("cannot run flywheel: " + Text.bytes(String.valueOf(e.getMessage())), "ProcessError");
        }
    }
}
