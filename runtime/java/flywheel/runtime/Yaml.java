package flywheel.runtime;

import java.util.ArrayList;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.regex.Pattern;

/**
 * yaml.parse: YAML 1.2 (core schema) documents as JSON values. Block mappings and sequences, flow
 * collections, plain, quoted, and block scalars, anchors and aliases, merge keys, comments, and
 * one document with optional --- and ... markers.
 */
final class Yaml {
    private static final Pattern DECIMAL = Pattern.compile("[-+]?[0-9]+");
    private static final Pattern BASED = Pattern.compile("0o[0-7]+|0x[0-9a-fA-F]+");
    private static final Pattern REAL = Pattern.compile("[-+]?(\\.[0-9]+|[0-9]+(\\.[0-9]*)?)([eE][-+]?[0-9]+)?");
    private static final Pattern SPECIAL = Pattern.compile("[-+]?\\.(inf|Inf|INF)|\\.(nan|NaN|NAN)");
    private static final class Line {
        int number, indent, blanks; // blank lines directly before this one
        String text; // content without indentation and comments
        String raw;  // content without indentation (block scalars keep '#')
    }
    private final List<Line> lines = new ArrayList<>();
    private int trailing, at;
    private final Map<String, Json> anchors = new HashMap<>();
    private int i; // the position in the text of a flow node

    private static Fail error(int line, String message) {
        return new Fail("YAML line " + line + ": " + message, "ValueError");
    }
    private static boolean blank(char c) {
        return c == ' ' || c == '\t';
    }
    private static String right(String s) {
        int n = s.length();
        while (n > 0 && (blank(s.charAt(n - 1)) || s.charAt(n - 1) == '\r'))
            --n;
        return s.substring(0, n);
    }
    private static String left(String s) {
        int n = 0;
        while (n < s.length() && blank(s.charAt(n)))
            ++n;
        return s.substring(n);
    }
    /**
     * The first `wanted` character outside quotes and brackets: a colon that ends a key, or a # that
     * starts a comment; -1 when there is none.
     */
    private static int find(String text, char wanted) {
        char quote = 0;
        int depth = 0;
        for (int i = 0; i < text.length(); ++i) {
            char c = text.charAt(i), before = i == 0 ? ' ' : text.charAt(i - 1);
            if (quote != 0) {
                if (c == '\\' && quote == '"')
                    ++i;
                else if (c == quote)
                    quote = 0;
                continue;
            }
            if ((c == '"' || c == '\'') && " \t[{,".indexOf(before) >= 0) {
                quote = c;
                continue;
            }
            if (c == wanted && (c == '#' ? blank(before)
                                         : depth == 0 && (i + 1 == text.length() || blank(text.charAt(i + 1)))))
                return i;
            if (c == '[' || c == '{')
                ++depth;
            else if (c == ']' || c == '}')
                --depth;
        }
        return -1;
    }
    private static boolean balanced(String text) {
        int depth = 0;
        char quote = 0;
        for (int i = 0; i < text.length(); ++i) {
            char c = text.charAt(i);
            if (quote != 0) {
                if (c == '\\' && quote == '"')
                    ++i;
                else if (c == quote)
                    quote = 0;
            } else if ((c == '"' || c == '\'') && (i == 0 || " \t[{,:".indexOf(text.charAt(i - 1)) >= 0))
                quote = c;
            else if (c == '[' || c == '{')
                ++depth;
            else if (c == ']' || c == '}')
                --depth;
        }
        return depth <= 0 && quote == 0;
    }
    private static boolean sequence(String text) {
        return text.equals("-") || text.startsWith("- ");
    }
    private String doubleQuoted(String s, int line) {
        StringBuilder out = new StringBuilder();
        for (++i; i < s.length(); ++i) {
            char c = s.charAt(i);
            if (c == '"') {
                ++i;
                return out.toString();
            }
            if (c != '\\') {
                out.append(c);
                continue;
            }
            if (++i >= s.length())
                throw error(line, "unterminated escape");
            c = s.charAt(i);
            int plain = "ntr0be /\"\\".indexOf(c);
            if (plain >= 0)
                out.append("\n\t\r\0\b\u001b /\"\\".charAt(plain));
            else if (c == 'N')
                Text.append(out, 0x85);
            else if (c == '_')
                Text.append(out, 0xa0);
            else if (c == 'x' || c == 'u' || c == 'U') {
                int n = c == 'x' ? 2 : c == 'u' ? 4 : 8;
                if (i + n >= s.length())
                    throw error(line, "incomplete escape");
                long v = 0;
                for (int k = 1; k <= n; ++k) {
                    int d = Text.hexDigit(s.charAt(i + k));
                    if (d < 0)
                        throw error(line, "invalid escape");
                    v = v * 16 + d;
                }
                if (!Text.validScalar(v))
                    throw error(line, "invalid Unicode escape");
                Text.append(out, (int) v);
                i += n;
            } else
                throw error(line, "unknown escape \\" + c);
        }
        throw error(line, "unterminated string");
    }
    private String singleQuoted(String s, int line) {
        StringBuilder out = new StringBuilder();
        for (++i; i < s.length(); ++i) {
            if (s.charAt(i) == '\'') {
                if (!s.startsWith("''", i)) {
                    ++i;
                    return out.toString();
                }
                ++i;
            }
            out.append(s.charAt(i));
        }
        throw error(line, "unterminated string");
    }
    /** Plain scalars resolve by the core schema: null, bool, int, float, otherwise string. */
    private static Json plain(String raw, int line) {
        String text = right(raw);
        switch (text) {
        case "":
        case "~":
        case "null":
        case "Null":
        case "NULL":
            return new Json(Json.NULL);
        case "true":
        case "True":
        case "TRUE":
            return new Json(Json.BOOL, "true");
        case "false":
        case "False":
        case "FALSE":
            return new Json(Json.BOOL, "false");
        default:
        }
        String number = text.startsWith("+") ? text.substring(1) : text;
        if (DECIMAL.matcher(text).matches()) {
            Long v = Text.parseInt(number);
            return new Json(Json.NUMBER, v == null ? number : v.toString());
        }
        if (BASED.matcher(text).matches())
            try {
                return new Json(Json.NUMBER, Long.toString(Long.parseLong(text.substring(2), text.charAt(1) == 'o' ? 8 : 16)));
            } catch (NumberFormatException e) {
                throw error(line, "integer out of range '" + text + "'");
            }
        if (SPECIAL.matcher(text).matches())
            throw error(line, "JSON values cannot hold inf or nan ('" + text + "')");
        if (REAL.matcher(text).matches()) {
            boolean negative = number.startsWith("-");
            String body = negative ? number.substring(1) : number;
            if (body.startsWith("."))
                body = "0" + body;
            int dot = body.indexOf('.');
            if (dot >= 0 && (dot + 1 == body.length() || !Text.digit(body.charAt(dot + 1))))
                body = body.substring(0, dot + 1) + "0" + body.substring(dot + 1);
            return new Json(Json.NUMBER, (negative ? "-" : "") + body);
        }
        return new Json(Json.TEXT, text);
    }
    private void spaces(String s) {
        while (i < s.length() && blank(s.charAt(i)))
            ++i;
    }
    private static boolean endsKey(String s, int i, String after) {
        return s.charAt(i) == ':' && (i + 1 == s.length() || after.indexOf(s.charAt(i + 1)) >= 0);
    }
    /** A flow node: [a, b], {k: v}, an alias, a quoted scalar, or a plain scalar. */
    private Json flow(String s, int line, boolean inside) {
        spaces(s);
        if (i >= s.length())
            return new Json(Json.NULL);
        char c = s.charAt(i);
        if (c == '[' || c == '{') {
            boolean list = c == '[';
            char close = list ? ']' : '}';
            Json out = new Json(list ? Json.LIST : Json.OBJECT);
            ++i;
            for (;;) {
                spaces(s);
                if (i >= s.length())
                    throw error(line, "expected '" + close + "'");
                if (s.charAt(i) == close) {
                    ++i;
                    return out;
                }
                if (list)
                    out.items.add(flow(s, line, true));
                else {
                    String name;
                    if (s.charAt(i) == '"')
                        name = doubleQuoted(s, line);
                    else if (s.charAt(i) == '\'')
                        name = singleQuoted(s, line);
                    else {
                        int start = i;
                        while (i < s.length() && ",}".indexOf(s.charAt(i)) < 0 && !endsKey(s, i, " ,}"))
                            ++i;
                        name = right(s.substring(start, i));
                    }
                    spaces(s);
                    Json value = new Json(Json.NULL);
                    if (i < s.length() && s.charAt(i) == ':') {
                        ++i;
                        value = flow(s, line, true);
                    }
                    out.fields.put(name, value);
                }
                spaces(s);
                if (i < s.length() && s.charAt(i) == ',')
                    ++i;
                else if (i >= s.length() || s.charAt(i) != close)
                    throw error(line, "expected ',' or '" + close + "'");
            }
        }
        if (c == '*') {
            int start = ++i;
            while (i < s.length() && " ,]}".indexOf(s.charAt(i)) < 0)
                ++i;
            Json found = anchors.get(s.substring(start, i));
            if (found == null)
                throw error(line, "unknown alias '*" + s.substring(start, i) + "'");
            return found;
        }
        if (c == '"')
            return new Json(Json.TEXT, doubleQuoted(s, line));
        if (c == '\'')
            return new Json(Json.TEXT, singleQuoted(s, line));
        int start = i;
        while (i < s.length() && !(inside && (",]}".indexOf(s.charAt(i)) >= 0 || endsKey(s, i, " ,]}"))))
            ++i;
        return plain(s.substring(start, i), line);
    }
    /** `|` or `>` scalars: the following lines indented past `parent`. */
    private Json block(String header, int parent) {
        boolean literal = header.charAt(0) == '|';
        boolean strip = header.indexOf('-') > 0, keep = header.indexOf('+') > 0;
        StringBuilder out = new StringBuilder();
        int indent = -1;
        char first = 0; // of the line before
        boolean any = false;
        for (; at < lines.size() && lines.get(at).indent > parent; ++at) {
            Line line = lines.get(at);
            if (indent < 0)
                indent = line.indent;
            String text = " ".repeat(Math.max(0, line.indent - indent)) + line.raw;
            if (any) {
                boolean fold = !literal && line.blanks == 0 && text.charAt(0) != ' ' && first != ' ';
                out.append(fold ? " " : "\n");
                out.append("\n".repeat(literal ? line.blanks : Math.max(0, line.blanks - 1)));
            }
            out.append(text);
            first = text.charAt(0);
            any = true;
        }
        if (any && !strip)
            out.append('\n');
        if (keep)
            out.append("\n".repeat(at < lines.size() ? lines.get(at).blanks : trailing));
        return new Json(Json.TEXT, out.toString());
    }
    /** The value after `key:` or `- ` on the same line, or (when empty) the block below. */
    private Json value(String rest, int indent, int line, boolean item) {
        rest = left(right(rest));
        String anchor = "";
        if (rest.startsWith("&")) {
            int space = rest.indexOf(' ');
            anchor = space < 0 ? rest.substring(1) : rest.substring(1, space);
            rest = space < 0 ? "" : left(rest.substring(space + 1));
        }
        if (rest.startsWith("!")) { // tags are ignored
            int space = rest.indexOf(' ');
            rest = space < 0 ? "" : left(rest.substring(space + 1));
        }
        Json result;
        Line next = at < lines.size() ? lines.get(at) : null;
        if (rest.isEmpty()) {
            // A block below; a sequence may sit at its mapping key's indentation.
            if (next != null && (next.indent > indent || (!item && next.indent == indent && sequence(next.text))))
                result = node(next.indent);
            else
                result = new Json(Json.NULL);
        } else if (rest.charAt(0) == '|' || rest.charAt(0) == '>')
            result = block(rest, indent);
        else {
            // Flow collections and quoted scalars may continue on more-indented lines; plain scalars
            // fold continuation lines into one.
            boolean structured = "[{\"'".indexOf(rest.charAt(0)) >= 0;
            for (; at < lines.size() && lines.get(at).indent > indent; ++at) {
                next = lines.get(at);
                if (structured ? balanced(rest) : rest.charAt(0) == '*' || next.blanks != 0 ||
                                                  find(next.text, ':') >= 0 || sequence(next.text))
                    break;
                rest += " " + next.text;
            }
            i = 0;
            result = flow(rest, line, false);
            spaces(rest);
            if (i < rest.length())
                throw error(line, "unexpected text after value: '" + rest.substring(i) + "'");
        }
        if (!anchor.isEmpty())
            anchors.put(anchor, result);
        return result;
    }
    private String key(String text, int line) {
        String t = right(text);
        i = 0;
        return t.startsWith("\"") ? doubleQuoted(t, line) : t.startsWith("'") ? singleQuoted(t, line) : t;
    }
    private void sameIndent(int indent) {
        if (at < lines.size() && lines.get(at).indent > indent)
            throw error(lines.get(at).number, "unexpected indentation");
    }
    private Json node(int indent) {
        Line first = lines.get(at);
        if (sequence(first.text)) {
            Json out = new Json(Json.LIST);
            while (at < lines.size() && lines.get(at).indent == indent && sequence(lines.get(at).text)) {
                Line line = lines.get(at);
                String after = line.text.length() > 1 ? line.text.substring(2) : "", rest = left(after);
                if (sequence(rest) || (find(rest, ':') >= 0 && rest.charAt(0) != '[' && rest.charAt(0) != '{')) {
                    // "- key: value" starts a nested node on the item's own line.
                    line.indent = indent + 2 + after.length() - rest.length();
                    line.text = rest;
                    line.raw = left(line.raw.substring(Math.min(1, line.raw.length())));
                    out.items.add(node(line.indent));
                } else {
                    ++at;
                    out.items.add(value(rest, indent, line.number, true));
                }
            }
            sameIndent(indent);
            return out;
        }
        if (find(first.text, ':') >= 0) {
            Json out = new Json(Json.OBJECT);
            var merged = new HashSet<String>();
            while (at < lines.size() && lines.get(at).indent == indent && !sequence(lines.get(at).text)) {
                Line line = lines.get(at);
                int colon = find(line.text, ':');
                if (colon < 0)
                    throw error(line.number, "expected 'key: value'");
                String name = key(line.text.substring(0, colon), line.number);
                ++at;
                Json v = value(line.text.substring(colon + 1), indent, line.number, false);
                if (name.equals("<<")) {
                    // Merge keys copy fields the mapping does not set itself.
                    for (Json source : v.kind == Json.LIST ? v.items : List.of(v)) {
                        if (source.kind != Json.OBJECT)
                            throw error(line.number, "<< merges mappings only");
                        source.fields.forEach((k, item) -> {
                            if (out.fields.putIfAbsent(k, item) == null)
                                merged.add(k);
                        });
                    }
                    continue;
                }
                if (out.fields.containsKey(name) && !merged.remove(name))
                    throw error(line.number, "duplicate key '" + name + "'");
                out.fields.put(name, v);
            }
            sameIndent(indent);
            return out;
        }
        ++at;
        return value(first.text, indent - 1, first.number, true);
    }

    Yaml(String source) {
        int number = 0, blanks = 0;
        boolean marker = false;
        for (String raw : source.split("\n", -1)) {
            ++number;
            if (raw.endsWith("\r"))
                raw = raw.substring(0, raw.length() - 1);
            if (lines.isEmpty() && raw.startsWith("%"))
                continue; // directives
            if (raw.startsWith("---") && (raw.length() == 3 || blank(raw.charAt(3)))) {
                if (!lines.isEmpty() || marker)
                    throw error(number, "only one YAML document is supported");
                marker = true;
                raw = raw.substring(3);
            }
            if (raw.equals("..."))
                break;
            int first = 0;
            while (first < raw.length() && raw.charAt(first) == ' ')
                ++first;
            String content = right(raw.substring(first));
            if (content.startsWith("\t"))
                throw error(number, "tabs cannot indent YAML");
            int hash = find(content, '#');
            String text = hash < 0 ? content : right(content.substring(0, hash));
            if (text.isEmpty()) {
                ++blanks;
                continue;
            }
            Line line = new Line();
            line.number = number;
            line.indent = first;
            line.blanks = blanks;
            line.text = text;
            line.raw = content;
            lines.add(line);
            blanks = 0;
        }
        // The text after the last newline is not a line when it is empty.
        trailing = source.endsWith("\n") ? Math.max(0, blanks - 1) : blanks;
    }
    Json run() {
        if (lines.isEmpty())
            return new Json(Json.NULL);
        Json result = node(lines.get(0).indent);
        if (at < lines.size())
            throw error(lines.get(at).number, "unexpected content");
        return result;
    }
}
