package flywheel.runtime;

import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;

/**
 * Reports of uncaught errors, in the format of include/flywheel/diagnostic.hpp: a traceback with
 * the source line of each call, color on terminals, and the last-error record.
 */
final class Report {
    private Report() {}
    private static final String RESET = "\033[0m", BOLD = "\033[1m", DIM = "\033[2m", RED = "\033[1;31m",
                                MAGENTA = "\033[1;35m", CYAN = "\033[36m", BLUE = "\033[34m";

    /** A place an error passed: line:col is the failing node, sline:scol to eline:ecol its expression. */
    private static final class Site {
        String file, function;
        final int[] at = new int[6]; // line, col, sline, scol, eline, ecol
        boolean same(Site s) {
            return file.equals(s.file) && function.equals(s.function) && at[0] == s.at[0] && at[1] == s.at[1];
        }
        String place() {
            return shown(file) + ":" + at[0] + ":" + (at[1] != 0 ? at[1] : 1);
        }
    }
    /** The program's check sites, one to a line of the `sites` resource. */
    private static List<Site> sites;

    private static synchronized Site site(int index) {
        if (sites == null) {
            sites = new ArrayList<>();
            try (var in = Report.class.getResourceAsStream("sites")) {
                for (String line : in == null ? new String[0] : Text.of(in.readAllBytes()).split("\n")) {
                    String[] part = line.split("\t", -1);
                    Site s = new Site();
                    s.file = part[0];
                    s.function = part[1];
                    for (int i = 0; i < 6; ++i)
                        s.at[i] = Integer.parseInt(part[i + 2]);
                    sites.add(s);
                }
            } catch (IOException | RuntimeException e) {
                // a damaged jar: errors are still reported, without places
            }
        }
        if (index < sites.size())
            return sites.get(index);
        Site s = new Site();
        s.file = s.function = "?";
        return s;
    }
    private static boolean on(String name) {
        String v = System.getenv(name);
        return v != null && !v.isEmpty() && !v.equals("0");
    }
    private static boolean color() {
        String no = System.getenv("NO_COLOR");
        if (no != null && !no.isEmpty())
            return false;
        if (on("FORCE_COLOR") || on("CLICOLOR_FORCE"))
            return true;
        if ("dumb".equals(System.getenv("TERM")))
            return false;
        if (flywheel.runtime.Files.WINDOWS)
            return System.console() != null && System.getenv("WT_SESSION") != null;
        try {
            return Files.readSymbolicLink(Path.of("/proc/self/fd/2")).toString().matches("/dev/(pts/|tty).*");
        } catch (IOException | RuntimeException e) {
            return System.console() != null;
        }
    }
    private static String paint(boolean on, String code, String text) {
        return on ? code + text + RESET : text;
    }
    private static boolean word(char c) {
        return Text.digit(c) || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c >= 0x80;
    }
    /** The end of the token at `at`: a name or number, a quoted literal, or a run of operators. */
    private static int tokenEnd(String s, int at) {
        int n = s.length(), e = at + 1;
        if (at >= n)
            return e;
        char c = s.charAt(at);
        String operators = "+-*/%=<>!&|^~?:.";
        if (word(c))
            while (e < n && (word(s.charAt(e)) || (Text.digit(c) && s.charAt(e) == '.')))
                ++e;
        else if (c == '"' || c == '\'') {
            while (e < n && s.charAt(e) != c)
                e += s.charAt(e) == '\\' ? 2 : 1;
            e = Math.min(e + 1, n);
        } else if (operators.indexOf(c) >= 0)
            while (e < n && e < at + 3 && operators.indexOf(s.charAt(e)) >= 0)
                ++e;
        return e;
    }
    private static int width(String s, int from, int to) {
        int w = 0;
        for (int i = from; i < to && i < s.length(); ++i)
            w += s.charAt(i) == '\t' ? 4 : (s.charAt(i) & 0xc0) != 0x80 ? 1 : 0;
        return w;
    }
    private static void excerpt(StringBuilder out, Site f, int gutter, boolean on, String[] source) {
        int[] at = f.at;
        if (at[0] < 1 || at[0] > source.length)
            return;
        String s = source[at[0] - 1];
        int n = s.length(), indent = 0;
        while (n > 0 && " \t\r".indexOf(s.charAt(n - 1)) >= 0)
            --n;
        s = s.substring(0, n);
        while (indent < n && (s.charAt(indent) == ' ' || s.charAt(indent) == '\t'))
            ++indent;
        if (indent == n)
            return;
        int focus = Math.min(Math.max(at[1] > 0 ? at[1] - 1 : indent, indent), n), start = focus, end;
        if (at[4] > 0) {
            if (at[2] < at[0])
                start = indent;
            else if (at[2] == at[0] && at[3] > 0)
                start = at[3] - 1;
            end = at[4] > at[0] || at[5] <= 0 ? n : at[5] - 1;
        } else
            end = tokenEnd(s, focus);
        start = Math.max(start, indent);
        if (focus < start || focus >= end)
            start = Math.min(start, focus);
        end = Math.min(end, n);
        if (end <= start)
            end = start + 1;
        int last = Math.min(tokenEnd(s, focus), end);
        String rest = focus == start ? "^" : "~", number = " ".repeat(gutter - Integer.toString(at[0]).length()) + at[0];
        int stop = Math.min(end, n);
        out.append("    ").append(paint(on, BLUE, number + " |")).append(' ')
            .append(s.substring(indent, start).replace("\t", "    "))
            .append(paint(on, BOLD, s.substring(start, stop).replace("\t", "    ")))
            .append(s.substring(stop).replace("\t", "    ")).append('\n');
        out.append("    ").append(paint(on, BLUE, " ".repeat(gutter) + " |")).append(' ')
            .append(" ".repeat(width(s, indent, start)))
            .append(paint(on, RED, rest.repeat(width(s, start, focus)) + "^".repeat(Math.max(1, width(s, focus, last))) +
                                   rest.repeat(width(s, last, end)))).append('\n');
    }
    private static String shown(String path) {
        if (path.isEmpty() || path.charAt(0) == '<')
            return path;
        try {
            Path p = Path.of(Text.unicode(path));
            if (!p.isAbsolute())
                return path;
            Path cwd = Path.of("").toAbsolutePath();
            for (Path base : new Path[] {cwd, cwd.toRealPath()})
                if (p.startsWith(base))
                    return Text.bytes(base.relativize(p).toString());
        } catch (IOException | RuntimeException e) {
            // shown as it is
        }
        return path;
    }
    private static final class Error {
        String type, message, docs;
        boolean bare; // `throw BadInput` without a message prints only the type
        final List<Site> frames = new ArrayList<>();
        int omitted, omittedAt;
        Throwable cause;
    }
    private static final String DOCS_URL = "https://flywheel.polymorphia.dev/#/errors/";

    /** Whether `pattern`, in which `*` stands for any text, fits all of `text`. */
    private static boolean fits(String pattern, String text) {
        int p = 0, at = 0, star = -1, retry = 0, n = pattern.length();
        while (at < text.length()) {
            if (p < n && pattern.charAt(p) == '*') {
                star = ++p;
                retry = at;
            } else if (p < n && pattern.charAt(p) == text.charAt(at)) {
                ++p;
                ++at;
            } else if (star >= 0) {
                p = star;
                at = ++retry;
            } else
                return false;
        }
        while (p < n && pattern.charAt(p) == '*')
            ++p;
        return p == n;
    }
    /** Where to read about an error: its own `docs`, or Flywheel's article (docsFor in diagnostic.hpp). */
    static String docs(String thrownType, Object value, String message) {
        String own = Core.thrownDocs(value);
        if (!own.isEmpty())
            return own;
        String type = Text.shownType(thrownType), best = "", fallback = "", other = "";
        boolean known = type.equals("usage") || type.equals("usage_error") || type.equals("MatchError");
        int score = -1;
        for (String entry : ErrorDocs.TABLE) {
            String[] lines = entry.split("\n");
            for (int i = 1; i < lines.length; ++i) {
                String line = lines[i];
                if (line.startsWith("type:")) {
                    if (line.equals("type:" + type)) {
                        fallback = lines[0];
                        known = true;
                    } else if (line.equals("type:other"))
                        other = lines[0];
                    continue;
                }
                int letters = 0;
                for (int k = 0; k < line.length(); ++k)
                    letters += line.charAt(k) != '*' ? 1 : 0;
                if (letters > score && fits(line, message)) {
                    score = letters;
                    best = lines[0];
                }
            }
        }
        return DOCS_URL + (!known ? other : !best.isEmpty() ? best : !fallback.isEmpty() ? fallback : other);
    }
    static String learnMore(String docs) {
        return learnMore(docs, color());
    }
    private static String learnMore(String docs, boolean on) {
        return "  " + paint(on, DIM, "learn more:") + " " + paint(on, CYAN, docs) + "\n";
    }
    private static Error pending() {
        Core.State s = Core.state();
        Error r = new Error();
        boolean[] has = {true};
        String text = Core.thrownText(s.value, has);
        r.type = Text.shownType(s.type);
        r.bare = has[0] && s.value instanceof Node && ((Node) s.value).kind == Obj.INSTANCE && text.isEmpty();
        r.message = text.isEmpty() ? "exception" : text;
        r.docs = docs(s.type, s.value, text);
        if (s.value instanceof Node.Rare)
            r.cause = ((Node.Rare) s.value).cause;
        // a deep stack keeps its innermost and outermost frames
        int n = s.trace.count, keep = 64, outer = 16;
        for (int i = 0; i < n; ++i) {
            if (n > keep && i >= keep - outer && i < n - outer) {
                if (r.omitted++ == 0)
                    r.omittedAt = r.frames.size();
                continue;
            }
            r.frames.add(site(s.trace.sites[i]));
        }
        if (s.trace.dropped > 0) {
            if (r.omitted == 0)
                r.omittedAt = r.frames.size();
            r.omitted += s.trace.dropped;
        }
        return r;
    }
    static void uncaught() {
        if (Core.state().value == null)
            return;
        Error r = pending();
        String virtual = Os.secret("FLYWHEEL_SOURCE_FILE");
        var sources = new HashMap<String, String[]>();
        boolean on = color();
        StringBuilder out = new StringBuilder(paint(on, RED, "Flywheel runtime error:") + " " + paint(on, MAGENTA, r.type));
        if (!r.bare)
            out.append(": ").append(paint(on, BOLD, r.message));
        out.append('\n');
        int gutter = 1;
        for (int i = 0; i < r.frames.size(); ++i) {
            Site f = r.frames.get(i);
            gutter = Math.max(gutter, Integer.toString(f.at[0]).length());
            if (!virtual.isEmpty() && f.file.equals(virtual)) {
                Site alias = new Site();
                alias.file = "<source>";
                alias.function = f.function;
                System.arraycopy(f.at, 0, alias.at, 0, 6);
                r.frames.set(i, alias);
            }
        }
        boolean covered = false;
        for (int i = 0; i < r.frames.size(); ++i) {
            Site f = r.frames.get(i);
            if (r.omitted > 0 && i == r.omittedAt && !covered)
                out.append(paint(on, DIM, "  ... " + r.omitted + " more frame" + (r.omitted == 1 ? "" : "s") + " ...")).append('\n');
            // recursion: the same call three times, then a count
            int repeats = 0, hidden = 0;
            while (i + repeats + 1 < r.frames.size() && f.same(r.frames.get(i + repeats + 1))) {
                if (r.omitted > 0 && i + repeats + 1 == r.omittedAt)
                    hidden = r.omitted;
                ++repeats;
            }
            at(out, f, on);
            String path = f.file.equals("<source>") ? Os.secret("FLYWHEEL_SOURCE_TEXT") : f.file;
            if (!path.isEmpty() && path.charAt(0) != '<') {
                String[] source = sources.computeIfAbsent(path, Report::read);
                if (source.length > 0)
                    excerpt(out, f, gutter, on, source);
            }
            if (repeats >= 3) {
                at(out, r.frames.get(i + 1), on);
                at(out, r.frames.get(i + 2), on);
                int more = repeats - 2 + hidden;
                out.append(paint(on, DIM, "  ... the same call " + more + " more time" + (more == 1 ? "" : "s") + " ...")).append('\n');
                covered |= hidden > 0;
                i += repeats;
            }
        }
        for (Throwable c = r.cause == null ? null : r.cause.getCause(); c != null; c = c.getCause())
            out.append("  caused by ").append(Text.bytes(c.toString())).append('\n');
        out.append(learnMore(r.docs, on));
        Out.error(out.toString());
        record(r);
        Core.state().clear();
    }
    private static void at(StringBuilder out, Site f, boolean on) {
        out.append("  ").append(paint(on, DIM, "at")).append(' ').append(paint(on, CYAN, f.place())).append(' ')
            .append(paint(on, DIM, "in")).append(' ').append(paint(on, BOLD, f.function)).append('\n');
    }
    private static String[] read(String path) {
        try {
            return Text.of(Files.readAllBytes(flywheel.runtime.Files.path(path))).split("\n", -1);
        } catch (IOException | RuntimeException e) {
            return new String[0];
        }
    }
    private static String escape(String s) {
        return s.replace("\\", "\\\\").replace("\n", "\\n").replace("\t", "\\t").replace("\r", "");
    }
    /** Keeps the error for `flywheel --error` when the compiler ran the program. */
    private static void record(Error r) {
        String record = Os.secret("FLYWHEEL_ERROR_RECORD"), source = Os.secret("FLYWHEEL_ERROR_SOURCE");
        if (record.isEmpty() || source.isEmpty())
            return;
        StringBuilder out = new StringBuilder("flywheel-error 1\nsource " + escape(source) + "\ntime " +
            System.currentTimeMillis() / 1000 + "\nkind " + (r.bare ? "bare" : "runtime") + "\ntype " + escape(r.type) +
            "\nmessage " + escape(r.message) + "\ndocs " + escape(r.docs) + "\n");
        if (r.omitted > 0)
            out.append("omitted ").append(r.omittedAt).append(' ').append(r.omitted).append('\n');
        for (Site f : r.frames) {
            out.append("frame");
            for (int n : f.at)
                out.append(' ').append(n);
            out.append("\t ").append(escape(f.file)).append("\nfn ").append(escape(f.function)).append('\n');
        }
        try {
            Path to = flywheel.runtime.Files.path(record), draft = flywheel.runtime.Files.path(record + ".tmp");
            Files.createDirectories(to.getParent());
            Files.write(draft, Text.raw(out.toString()));
            Files.move(draft, to, java.nio.file.StandardCopyOption.REPLACE_EXISTING);
        } catch (IOException | RuntimeException e) {
            // the record is a convenience
        }
    }
    /** Takes the pending error as a Java exception, its stack trace the Flywheel calls it passed. */
    static FlywheelError take() {
        Error r = pending();
        var trace = new StackTraceElement[r.frames.size()];
        for (int i = 0; i < trace.length; ++i) {
            Site f = r.frames.get(i);
            trace[i] = new StackTraceElement("flywheel", Text.unicode(f.function), Text.unicode(shown(f.file)), f.at[0]);
        }
        Core.state().clear();
        return new FlywheelError(Text.unicode(r.type), r.bare ? "" : Text.unicode(r.message), trace, r.cause);
    }
    /** Recursion too deep: the program ends, as natively. */
    static void overflow() {
        Out.error("Flywheel runtime error: stack overflow (recursion too deep or unbounded)\n" +
            learnMore(DOCS_URL + "stack-overflow", false));
        Runtime.getRuntime().halt(1);
    }
}
