package flywheel.runtime;

import java.util.ArrayList;
import java.util.TreeMap;

final class Json {
    static final int NULL = 0, BOOL = 1, NUMBER = 2, TEXT = 3, LIST = 4, OBJECT = 5;
    static final String[] KINDS = {"null", "bool", "number", "string", "array", "object"};
    int kind;
    String text = "";
    ArrayList<Json> items;
    TreeMap<String, Json> fields;

    Json(int kind) {
        this(kind, "");
    }
    Json(int kind, String text) {
        this.kind = kind;
        this.text = text;
        if (kind == LIST)
            items = new ArrayList<>();
        if (kind == OBJECT)
            fields = new TreeMap<>();
    }
    Json copy() {
        Json out = new Json(kind, text);
        if (items != null)
            for (Json i : items)
                out.items.add(i.copy());
        if (fields != null)
            fields.forEach((k, v) -> out.fields.put(k, v.copy()));
        return out;
    }

    static String quote(String s) {
        int i = 0;
        for (; i < s.length(); ++i) {
            char c = s.charAt(i);
            if (c < 32 || c == '"' || c == '\\')
                break;
        }
        if (i == s.length())
            return "\"" + s + "\"";
        StringBuilder out = new StringBuilder(s.length() + 8).append('"');
        for (i = 0; i < s.length(); ++i) {
            char c = s.charAt(i);
            switch (c) {
            case '"':
            case '\\':
                out.append('\\').append(c);
                break;
            case '\n':
                out.append("\\n");
                break;
            case '\r':
                out.append("\\r");
                break;
            case '\t':
                out.append("\\t");
                break;
            case '\b':
                out.append("\\b");
                break;
            case '\f':
                out.append("\\f");
                break;
            default:
                if (c < 32)
                    out.append("\\u00").append(Text.HEX.charAt(c >> 4)).append(Text.HEX.charAt(c & 15));
                else
                    out.append(c);
            }
        }
        return out.append('"').toString();
    }
    static void line(StringBuilder out, int indent, int level) {
        if (indent > 0) {
            out.append('\n');
            for (int i = 0; i < indent * level; ++i)
                out.append(' ');
        }
    }
    void render(StringBuilder out, int indent, int depth) {
        boolean first = true;
        switch (kind) {
        case NULL:
            out.append("null");
            break;
        case BOOL:
        case NUMBER:
            out.append(text);
            break;
        case TEXT:
            out.append(quote(text));
            break;
        case LIST:
            out.append('[');
            for (Json v : items) {
                if (!first)
                    out.append(',');
                line(out, indent, depth + 1);
                v.render(out, indent, depth + 1);
                first = false;
            }
            if (!first)
                line(out, indent, depth);
            out.append(']');
            break;
        default:
            out.append('{');
            for (var e : fields.entrySet()) {
                if (!first)
                    out.append(',');
                line(out, indent, depth + 1);
                out.append(quote(e.getKey())).append(indent > 0 ? ": " : ":");
                e.getValue().render(out, indent, depth + 1);
                first = false;
            }
            if (!first)
                line(out, indent, depth);
            out.append('}');
        }
    }
    String render() {
        StringBuilder out = new StringBuilder();
        render(out, 0, 0);
        return out.toString();
    }

    static Json parse(String source) {
        Parser p = new Parser(source);
        Json out = p.value(0);
        p.space();
        if (p.at != source.length())
            throw p.error();
        return out;
    }
    private static final class Parser {
        final String s;
        int at;
        Parser(String s) {
            this.s = s;
        }
        Fail error() {
            return new Fail("invalid JSON at byte " + at, "JsonError");
        }
        void space() {
            while (at < s.length() && " \r\n\t".indexOf(s.charAt(at)) >= 0)
                ++at;
        }
        boolean accept(char c) {
            space();
            if (at < s.length() && s.charAt(at) == c) {
                ++at;
                return true;
            }
            return false;
        }
        int hex4() {
            int n = 0;
            for (int i = 0; i < 4; ++i) {
                if (at == s.length())
                    throw error();
                int d = Text.hexDigit(s.charAt(at++));
                if (d < 0)
                    throw error();
                n = n * 16 + d;
            }
            return n;
        }
        String text() {
            if (!accept('"'))
                throw error();
            StringBuilder out = new StringBuilder();
            while (at < s.length()) {
                char c = s.charAt(at++);
                if (c == '"')
                    return out.toString();
                if (c < 0x20)
                    throw error();
                if (c != '\\') {
                    out.append(c);
                    continue;
                }
                if (at == s.length())
                    throw error();
                switch (s.charAt(at++)) {
                case '"':
                    out.append('"');
                    break;
                case '\\':
                    out.append('\\');
                    break;
                case '/':
                    out.append('/');
                    break;
                case 'b':
                    out.append('\b');
                    break;
                case 'f':
                    out.append('\f');
                    break;
                case 'n':
                    out.append('\n');
                    break;
                case 'r':
                    out.append('\r');
                    break;
                case 't':
                    out.append('\t');
                    break;
                case 'u': {
                    int n = hex4();
                    if (n >= 0xd800 && n <= 0xdbff) {
                        if (!s.startsWith("\\u", at))
                            throw error();
                        at += 2;
                        int low = hex4();
                        if (low < 0xdc00 || low > 0xdfff)
                            throw error();
                        n = 0x10000 + ((n - 0xd800) << 10) + (low - 0xdc00);
                    } else if (n >= 0xdc00 && n <= 0xdfff)
                        throw error();
                    Text.append(out, n);
                    break;
                }
                default:
                    throw error();
                }
            }
            throw error();
        }
        void digits() {
            int start = at;
            while (at < s.length() && s.charAt(at) >= '0' && s.charAt(at) <= '9')
                ++at;
            if (start == at)
                throw error();
        }
        Json value(int depth) {
            if (depth > 256)
                throw new Fail("JSON nesting exceeds 256", "JsonError");
            space();
            if (at == s.length())
                throw error();
            char c = s.charAt(at);
            if (c == '"')
                return new Json(TEXT, text());
            if (accept('{')) {
                Json out = new Json(OBJECT);
                if (accept('}'))
                    return out;
                do {
                    String key = text();
                    if (!accept(':'))
                        throw error();
                    if (out.fields.put(key, value(depth + 1)) != null)
                        throw new Fail("duplicate JSON object key '" + key + "'", "JsonError");
                } while (accept(','));
                if (!accept('}'))
                    throw error();
                return out;
            }
            if (accept('[')) {
                Json out = new Json(LIST);
                if (accept(']'))
                    return out;
                do
                    out.items.add(value(depth + 1));
                while (accept(','));
                if (!accept(']'))
                    throw error();
                return out;
            }
            for (String word : new String[] {"null", "true", "false"})
                if (s.startsWith(word, at)) {
                    at += word.length();
                    return new Json(word.equals("null") ? NULL : BOOL, word);
                }
            int begin = at;
            if (c == '-')
                ++at;
            if (at == s.length())
                throw error();
            if (s.charAt(at) == '0')
                ++at;
            else
                digits();
            if (at < s.length() && s.charAt(at) == '.') {
                ++at;
                digits();
            }
            if (at < s.length() && (s.charAt(at) == 'e' || s.charAt(at) == 'E')) {
                ++at;
                if (at < s.length() && (s.charAt(at) == '+' || s.charAt(at) == '-'))
                    ++at;
                digits();
            }
            return new Json(NUMBER, s.substring(begin, at));
        }
    }
}
