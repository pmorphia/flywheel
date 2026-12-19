package flywheel.runtime;

import java.util.ArrayList;
import java.util.Collections;
import java.util.IdentityHashMap;
import java.util.List;
import java.util.Set;
import java.util.regex.Pattern;

/** toml.parse: TOML 1.0 documents as JSON values (dates and times become strings). */
final class Toml {
    private static final Pattern DATE = Pattern.compile(
        "\\d{4}-\\d{2}-\\d{2}([Tt ]\\d{2}:\\d{2}(:\\d{2}(\\.\\d+)?)?([Zz]|[+-]\\d{2}:\\d{2})?)?|\\d{2}:\\d{2}(:\\d{2}(\\.\\d+)?)?");
    private static final Pattern INTEGER = Pattern.compile("[+-]?(0|[1-9]\\d*)");
    private static final Pattern REAL = Pattern.compile("[+-]?(0|[1-9]\\d*)(\\.\\d+)?([eE][+-]?\\d+)?");
    private final String s;
    private int i, line = 1;
    private final Json root = new Json(Json.OBJECT);
    // tables declared by headers, and inline tables, which are sealed
    private final Set<Json> defined = Collections.newSetFromMap(new IdentityHashMap<>());
    private final Set<Json> sealed = Collections.newSetFromMap(new IdentityHashMap<>());

    Toml(String s) {
        this.s = s;
    }
    private Fail error(String message) {
        return new Fail("TOML line " + line + ": " + message, "ValueError");
    }
    private boolean at(char c) {
        return i < s.length() && s.charAt(i) == c;
    }
    private void spaces() {
        while (at(' ') || at('\t'))
            ++i;
    }
    private void comment() {
        spaces();
        if (at('#'))
            while (i < s.length() && s.charAt(i) != '\n')
                ++i;
    }
    /** Spaces, newlines, and comments. */
    private void blank() {
        for (;;) {
            comment();
            if (at('\n'))
                ++i;
            else if (s.startsWith("\r\n", i))
                i += 2;
            else
                return;
            ++line;
        }
    }
    private void endOfLine() {
        comment();
        if (i >= s.length())
            return;
        if (at('\r'))
            ++i;
        if (!at('\n'))
            throw error("expected the end of the line");
        ++i;
        ++line;
    }
    private static boolean alnum(char c) {
        return Text.digit(c) || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
    }
    private String key() {
        if (at('"'))
            return basic(false);
        if (at('\''))
            return literal(false);
        int start = i;
        while (i < s.length() && (alnum(s.charAt(i)) || s.charAt(i) == '_' || s.charAt(i) == '-'))
            ++i;
        if (start == i)
            throw error("expected a key");
        return s.substring(start, i);
    }
    private List<String> dotted() {
        var parts = new ArrayList<String>();
        for (;; ++i) {
            spaces();
            parts.add(key());
            spaces();
            if (!at('.'))
                return parts;
        }
    }
    private void escape(StringBuilder out) {
        if (++i >= s.length())
            throw error("unterminated escape");
        char c = s.charAt(i++);
        int plain = "btnfre\"\\".indexOf(c);
        if (plain >= 0) {
            out.append("\b\t\n\f\r\u001b\"\\".charAt(plain));
            return;
        }
        if (c != 'u' && c != 'U')
            throw error("unknown escape \\" + c);
        int n = c == 'u' ? 4 : 8;
        if (i + n > s.length())
            throw error("incomplete Unicode escape");
        long v = 0;
        for (int k = 0; k < n; ++k) {
            int d = Text.hexDigit(s.charAt(i + k));
            if (d < 0)
                throw error("invalid Unicode escape");
            v = v * 16 + d;
        }
        if (!Text.validScalar(v))
            throw error("invalid Unicode scalar in escape");
        Text.append(out, (int) v);
        i += n;
    }
    private void openMultiline() {
        i += 3;
        if (at('\n')) {
            ++i;
            ++line;
        } else if (s.startsWith("\r\n", i)) {
            i += 2;
            ++line;
        }
    }
    private String basic(boolean multiline) {
        StringBuilder out = new StringBuilder();
        if (multiline && s.startsWith("\"\"\"", i)) {
            openMultiline();
            for (;;) {
                if (i >= s.length())
                    throw error("unterminated multi-line string");
                if (s.startsWith("\"\"\"", i)) {
                    i += 3;
                    // Up to two extra quotes belong to the content.
                    for (int extra = 0; extra < 2 && at('"'); ++extra)
                        out.append(s.charAt(i++));
                    return out.toString();
                }
                if (at('\\')) {
                    int k = i + 1;
                    while (k < s.length() && (s.charAt(k) == ' ' || s.charAt(k) == '\t'))
                        ++k;
                    if (k < s.length() && (s.charAt(k) == '\n' || s.charAt(k) == '\r')) {
                        // A line-ending backslash trims the newline and following whitespace.
                        for (i = k; i < s.length() && Strings.space(s.charAt(i)); ++i)
                            if (s.charAt(i) == '\n')
                                ++line;
                        continue;
                    }
                    escape(out);
                    continue;
                }
                if (at('\n'))
                    ++line;
                out.append(s.charAt(i++));
            }
        }
        ++i;
        for (;;) {
            if (i >= s.length() || at('\n'))
                throw error("unterminated string");
            if (at('"')) {
                ++i;
                return out.toString();
            }
            if (at('\\'))
                escape(out);
            else
                out.append(s.charAt(i++));
        }
    }
    private String literal(boolean multiline) {
        if (multiline && s.startsWith("'''", i)) {
            openMultiline();
            int end = s.indexOf("'''", i);
            if (end < 0)
                throw error("unterminated multi-line string");
            while (end + 3 < s.length() && s.charAt(end + 3) == '\'')
                ++end;
            String out = s.substring(i, end);
            line += (int) out.chars().filter(c -> c == '\n').count();
            i = end + 3;
            return out;
        }
        int end = ++i;
        while (end < s.length() && s.charAt(end) != '\'' && s.charAt(end) != '\n')
            ++end;
        if (end == s.length() || s.charAt(end) != '\'')
            throw error("unterminated string");
        String out = s.substring(i, end);
        i = end + 1;
        return out;
    }
    private Json scalar() {
        int start = i;
        while (i < s.length() && ",]}\n#\r".indexOf(s.charAt(i)) < 0)
            ++i;
        String token = s.substring(start, i);
        while (token.endsWith(" ") || token.endsWith("\t"))
            token = token.substring(0, token.length() - 1);
        if (token.equals("true") || token.equals("false"))
            return new Json(Json.BOOL, token);
        if (token.matches("[+-]?(inf|nan)"))
            throw error("JSON values cannot hold inf or nan ('" + token + "')");
        if (DATE.matcher(token).matches())
            return new Json(Json.TEXT, token);
        for (int k = 0; k < token.length(); ++k)
            if (token.charAt(k) == '_' && (k == 0 || k + 1 == token.length() || !alnum(token.charAt(k - 1)) ||
                                           !alnum(token.charAt(k + 1))))
                throw error("misplaced '_' in number '" + token + "'");
        String digits = token.replace("_", "");
        if (digits.matches("0[xob].+")) {
            try {
                return new Json(Json.NUMBER, Long.toString(Long.parseLong(unsigned(digits.substring(2)),
                    digits.charAt(1) == 'x' ? 16 : digits.charAt(1) == 'o' ? 8 : 2)));
            } catch (NumberFormatException e) {
                throw error("invalid integer '" + token + "'");
            }
        }
        if (INTEGER.matcher(digits).matches())
            try {
                return new Json(Json.NUMBER, Long.toString(Long.parseLong(digits)));
            } catch (NumberFormatException e) {
                throw error("integer out of range '" + token + "'");
            }
        if (REAL.matcher(digits).matches())
            return new Json(Json.NUMBER, digits.startsWith("+") ? digits.substring(1) : digits);
        throw error(token.isEmpty() ? "expected a value" : "invalid value '" + token + "'");
    }
    private static String unsigned(String digits) {
        if (digits.startsWith("+") || digits.startsWith("-"))
            throw new NumberFormatException();
        return digits;
    }
    private Json value() {
        spaces();
        if (at('"'))
            return new Json(Json.TEXT, basic(true));
        if (at('\''))
            return new Json(Json.TEXT, literal(true));
        if (at('[')) {
            ++i;
            Json array = new Json(Json.LIST);
            for (;;) {
                blank();
                if (at(']')) {
                    ++i;
                    return array;
                }
                array.items.add(value());
                blank();
                if (at(','))
                    ++i;
                else if (!at(']'))
                    throw error("expected ',' or ']' in array");
            }
        }
        if (!at('{'))
            return scalar();
        ++i;
        Json table = new Json(Json.OBJECT);
        spaces();
        while (!at('}')) {
            var path = dotted();
            if (!at('='))
                throw error("expected '=' in inline table");
            ++i;
            assign(table, path, value());
            spaces();
            if (at('}'))
                break;
            if (!at(','))
                throw error("expected ',' or '}' in inline table");
            ++i;
        }
        ++i;
        sealed.add(table);
        return table;
    }
    private Json descend(Json table, String name, boolean key) {
        Json slot = table.fields.computeIfAbsent(name, k -> new Json(Json.OBJECT));
        if (slot.kind == Json.LIST && !key && !slot.items.isEmpty() &&
            slot.items.get(slot.items.size() - 1).kind == Json.OBJECT)
            return slot.items.get(slot.items.size() - 1); // [a.b] inside the latest [[a]]
        if (slot.kind != Json.OBJECT || sealed.contains(slot))
            throw error("key '" + name + "' is already defined");
        return slot;
    }
    private void assign(Json table, List<String> path, Json v) {
        String last = path.get(path.size() - 1);
        for (String name : path.subList(0, path.size() - 1))
            table = descend(table, name, true);
        if (table.fields.putIfAbsent(last, v) != null)
            throw error("key '" + last + "' is already defined");
    }
    Json run() {
        Json current = root;
        for (;;) {
            blank();
            if (i >= s.length())
                return root;
            if (!at('[')) {
                var path = dotted();
                if (!at('='))
                    throw error("expected '=' after key");
                ++i;
                assign(current, path, value());
                endOfLine();
                continue;
            }
            boolean array = s.startsWith("[[", i);
            i += array ? 2 : 1;
            var path = dotted();
            if (!s.startsWith(array ? "]]" : "]", i))
                throw error("expected ']' after table name");
            i += array ? 2 : 1;
            String last = path.get(path.size() - 1);
            Json t = root;
            for (String name : path.subList(0, path.size() - 1))
                t = descend(t, name, false);
            Json slot = t.fields.computeIfAbsent(last, k -> new Json(array ? Json.LIST : Json.OBJECT));
            if (array) {
                if (slot.kind != Json.LIST)
                    throw error("'" + last + "' is not an array of tables");
                current = new Json(Json.OBJECT);
                slot.items.add(current);
            } else {
                if (slot.kind != Json.OBJECT || sealed.contains(slot) || !defined.add(slot))
                    throw error("table '" + last + "' is already defined");
                current = slot;
            }
            endOfLine();
        }
    }
}
