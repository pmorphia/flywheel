package flywheel.runtime;

import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.Map;
import java.util.regex.Matcher;
import java.util.regex.Pattern;
import java.util.regex.PatternSyntaxException;

/** The regex module: ECMAScript syntax, rewritten for java.util.regex. */
public final class Regex {
    private Regex() {}
    private static final Map<String, Pattern> cache = new LinkedHashMap<>() {
        private static final long serialVersionUID = 1;
        @Override protected boolean removeEldestEntry(Map.Entry<String, Pattern> eldest) {
            return size() > 128;
        }
    };
    /** Where the two syntaxes differ: `.`, `$`, and what is special inside a character class. */
    private static String translate(String p) {
        StringBuilder out = new StringBuilder();
        boolean set = false;
        for (int i = 0; i < p.length(); ++i) {
            char c = p.charAt(i);
            if (c == '\\' && i + 1 < p.length()) {
                out.append(c).append(p.charAt(++i));
                continue;
            }
            if (set) {
                int end;
                if (c == '[' && i + 1 < p.length() && p.charAt(i + 1) == ':' && (end = p.indexOf(":]", i + 2)) > 0) {
                    String name = p.substring(i + 2, end);
                    out.append("\\p{").append(name.equals("xdigit") ? "XDigit" : name.isEmpty() ? name
                        : Character.toUpperCase(name.charAt(0)) + name.substring(1)).append('}');
                    i = end + 1;
                    continue;
                }
                if (c == '[' || c == '&' || c == '^')
                    out.append('\\');
                set = c != ']';
                out.append(c);
                continue;
            }
            if (c == '.')
                out.append("[^\\n\\r]");
            else if (c == '$')
                out.append("\\z");
            else if (c == '[') {
                set = true;
                boolean not = i + 1 < p.length() && p.charAt(i + 1) == '^';
                int first = i + (not ? 2 : 1);
                if (first < p.length() && p.charAt(first) == ']') { // [] matches nothing, [^] anything
                    out.append(not ? "[\\s\\S]" : "(?!)");
                    i = first;
                    set = false;
                    continue;
                }
                out.append(not ? "[^" : "[");
                i = first - 1;
            } else
                out.append(c);
        }
        return out.toString();
    }
    private static Pattern compile(Object pattern) {
        String p = Core.text(pattern);
        synchronized (cache) {
            Pattern out = cache.get(p);
            if (out == null)
                try {
                    out = Pattern.compile(translate(Text.unicode(p)));
                    cache.put(p, out);
                } catch (PatternSyntaxException e) {
                    throw new Fail("invalid regular expression '" + p + "': " + Text.bytes(e.getDescription()), "RegexError");
                }
            return out;
        }
    }
    private static Matcher matcher(Object pattern, Object text) {
        return compile(pattern).matcher(Text.unicode(Core.text(text)));
    }
    private static boolean find(Matcher m) {
        try {
            return m.find();
        } catch (StackOverflowError e) {
            throw new Fail("regular expression failed: the text needs too much recursion", "RegexError");
        }
    }
    public static long fw_regex_test(Object pattern, Object text, long full) throws Fail {
        Matcher m = matcher(pattern, text);
        return (full != 0 ? m.matches() : find(m)) ? 1 : 0;
    }
    public static Obj fw_regex_find(Frame f, Object pattern, Object text) throws Fail {
        Matcher m = matcher(pattern, text);
        return find(m) ? Core.string(f, Text.bytes(m.group())) : null;
    }
    /** 0 find_all (whole matches), 1 the groups of the first match (null when nothing matches). */
    public static Obj fw_regex_list(Frame f, Object pattern, Object text, long groups) throws Fail {
        Matcher m = matcher(pattern, text);
        var out = new ArrayList<String>();
        if (groups != 0) {
            if (!find(m))
                return null;
            for (int i = 1; i <= m.groupCount(); ++i)
                out.add(m.group(i) == null ? "" : Text.bytes(m.group(i)));
        } else
            while (find(m))
                out.add(Text.bytes(m.group()));
        return Strings.array(f, out);
    }
    /** $1, $12, $&amp;, $`, $', and $$ in a replacement. */
    private static void expand(String r, Matcher m, String text, StringBuilder out) {
        for (int i = 0; i < r.length(); ++i) {
            char c = r.charAt(i), next = i + 1 < r.length() ? r.charAt(i + 1) : 0;
            if (c != '$' || next == 0) {
                out.append(c);
                continue;
            }
            ++i;
            if (next == '$')
                out.append('$');
            else if (next == '&')
                out.append(m.group());
            else if (next == '`')
                out.append(text, 0, m.start());
            else if (next == '\'')
                out.append(text, m.end(), text.length());
            else if (Text.digit(next)) {
                int n = next - '0';
                if (i + 1 < r.length() && Text.digit(r.charAt(i + 1)))
                    n = n * 10 + r.charAt(++i) - '0';
                if (n <= m.groupCount() && m.group(n) != null)
                    out.append(m.group(n));
            } else
                out.append('$').append(next);
        }
    }
    public static Obj fw_regex_replace(Frame f, Object pattern, Object text, Object replacement) throws Fail {
        String s = Text.unicode(Core.text(text)), r = Text.unicode(Core.text(replacement));
        Matcher m = compile(pattern).matcher(s);
        StringBuilder out = new StringBuilder();
        int last = 0;
        for (; find(m); last = m.end()) {
            out.append(s, last, m.start());
            expand(r, m, s, out);
        }
        return Core.string(f, Text.bytes(out.append(s, last, s.length()).toString()));
    }
    public static Obj fw_regex_split(Frame f, Object pattern, Object text) throws Fail {
        String s = Text.unicode(Core.text(text));
        Matcher m = compile(pattern).matcher(s);
        var out = new ArrayList<String>();
        int last = 0;
        boolean any = false;
        for (; find(m); last = m.end(), any = true)
            out.add(Text.bytes(s.substring(last, m.start())));
        if (!any || last < s.length())
            out.add(Text.bytes(s.substring(last)));
        return Strings.array(f, out);
    }
}
