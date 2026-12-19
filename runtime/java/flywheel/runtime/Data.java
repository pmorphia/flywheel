package flywheel.runtime;

import java.util.Collections;
import java.util.IdentityHashMap;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.ArrayList;

/** JSON values, encoding any value as JSON, and the html, toml, and yaml parsers. */
public final class Data {
    private Data() {}

    static Obj json(Frame f, Json j) {
        var out = Core.own(f, new Node.Rare(Obj.JSON));
        out.json = j;
        return out;
    }
    static Json json(Object o) {
        if (!(o instanceof Node.Rare) || ((Node.Rare) o).json == null)
            throw new Fail("expected JSON value", "JsonError");
        return ((Node.Rare) o).json;
    }
    private static Json json(Object o, int kind, String name) {
        Json j = json(o);
        if (j.kind != kind)
            throw new Fail("expected JSON " + name, "JsonError");
        return j;
    }
    public static Obj fw_json_parse(Frame f, Object text) throws Fail {
        return json(f, Json.parse(Core.text(text)));
    }
    public static Obj fw_json_stringify(Frame f, Object value) throws Fail {
        return Core.string(f, json(value).render());
    }
    public static Obj fw_json_kind(Frame f, Object value) throws Fail {
        return Core.string(f, Json.KINDS[json(value).kind]);
    }
    public static long fw_json_has(Object value, Object key) throws Fail {
        return json(value, Json.OBJECT, "object").fields.containsKey(Core.text(key)) ? 1 : 0;
    }
    public static Obj fw_json_get(Frame f, Object value, Object key) throws Fail {
        Json found = json(value, Json.OBJECT, "object").fields.get(Core.text(key));
        if (found == null)
            throw new Fail("missing JSON field '" + Core.text(key) + "'", "JsonError");
        return json(f, found);
    }
    public static Obj fw_json_string(Frame f, Object value) throws Fail {
        return Core.string(f, json(value, Json.TEXT, "string").text);
    }
    public static long fw_json_int(Object value) throws Fail {
        Long n = Text.parseInt(json(value, Json.NUMBER, "integer").text);
        if (n == null)
            throw new Fail("JSON integer out of range or non-integral", "JsonError");
        return n;
    }
    public static double fw_json_real(Object value) throws Fail {
        Double d = Text.parseReal(json(value, Json.NUMBER, "number").text);
        if (d == null)
            throw new Fail("JSON number out of range", "JsonError");
        return d;
    }
    public static long fw_json_bool(Object value) throws Fail {
        return json(value, Json.BOOL, "boolean").text.equals("true") ? 1 : 0;
    }
    public static Obj fw_json_at(Frame f, Object value, long index) throws Fail {
        var items = json(value, Json.LIST, "array").items;
        if (index < 0 || index >= items.size())
            throw new Fail("JSON array index out of bounds", "IndexError");
        return json(f, items.get((int) index));
    }
    public static long fw_json_length(Object value) throws Fail {
        Json j = json(value);
        if (j.kind == Json.LIST)
            return j.items.size();
        if (j.kind == Json.OBJECT)
            return j.fields.size();
        throw new Fail("expected JSON array or object", "JsonError");
    }
    /** 0 items (array elements), 1 keys (object field names). */
    public static Obj fw_json_list(Frame f, Object value, long keys) throws Fail {
        if (keys != 0)
            return Strings.array(f, new ArrayList<>(json(value, Json.OBJECT, "object").fields.keySet()));
        var items = json(value, Json.LIST, "array").items;
        Node out = Core.node(f, Obj.ARRAY);
        for (Json item : items) {
            var element = new Node.Rare(Obj.JSON);
            element.json = item;
            out.slots.addRef(element);
        }
        return out;
    }
    public static long fw_json_is_null(Object value) throws Fail {
        return json(value).kind == Json.NULL ? 1 : 0;
    }

    // Encoding ------------------------------------------------------------------------------------
    static String encode(Slot s, int indent) {
        StringBuilder out = new StringBuilder();
        slot(s, out, indent, 0, Collections.newSetFromMap(new IdentityHashMap<>()));
        return out.toString();
    }
    private static void slot(Slot s, StringBuilder out, int indent, int depth, Set<Object> active) {
        switch (s.base()) {
        case Slot.REF:
            object(s.o, out, indent, depth, active);
            return;
        case Slot.REAL:
            if (Double.isNaN(s.real()) || Double.isInfinite(s.real()))
                throw new Fail("JSON cannot represent NaN or infinity", "JsonError");
            out.append(Format.value(s));
            return;
        case Slot.CHAR:
        case Slot.ENUM:
            out.append(Json.quote(Format.value(s)));
            return;
        default:
            out.append(Format.value(s));
        }
    }
    private static void field(boolean first, String name, Slot value, StringBuilder out, int indent, int depth,
                              Set<Object> active) {
        if (!first)
            out.append(',');
        Json.line(out, indent, depth + 1);
        out.append(Json.quote(name)).append(indent > 0 ? ": " : ":");
        slot(value, out, indent, depth + 1, active);
    }
    private static void object(Object o, StringBuilder out, int indent, int depth, Set<Object> active) {
        if (o == null) {
            out.append("null");
            return;
        }
        if (depth > 256)
            throw new Fail("JSON nesting exceeds 256", "JsonError");
        if (!(o instanceof Obj))
            throw new Fail("this value cannot be encoded as JSON", "JsonError");
        Obj p = (Obj) o;
        switch (p.kind) {
        case Obj.STRING:
            out.append(Json.quote(p.text));
            return;
        case Obj.JSON:
            ((Node.Rare) p).json.render(out, indent, depth);
            return;
        case Obj.BOX:
            slot(Core.boxed(p), out, indent, depth, active);
            return;
        case Obj.ELEMENT:
            out.append(Json.quote(Format.object(p)));
            return;
        case Obj.CLOSURE:
        case Obj.WEAK:
        case Obj.RESOURCE:
            throw new Fail("this value cannot be encoded as JSON", "JsonError");
        default:
        }
        if (!active.add(p))
            throw new Fail("cannot encode a reference cycle as JSON", "JsonError");
        Node n = (Node) p;
        Slot[] slots, keys = {};
        synchronized (n) {
            slots = Core.items(n);
            if (n instanceof Table) {
                keys = new Slot[((Table) n).keys.size];
                for (int i = 0; i < keys.length; ++i)
                    keys[i] = ((Table) n).keys.get(i);
            }
        }
        switch (p.kind) {
        case Obj.ARRAY:
        case Obj.TUPLE:
        case Obj.SET: {
            Slot[] items = p.kind == Obj.SET ? keys : slots;
            out.append('[');
            for (int i = 0; i < items.length; ++i) {
                if (i > 0)
                    out.append(',');
                Json.line(out, indent, depth + 1);
                slot(items[i], out, indent, depth + 1, active);
            }
            if (items.length > 0)
                Json.line(out, indent, depth);
            out.append(']');
            break;
        }
        case Obj.MAP:
        case Obj.INSTANCE:
            out.append('{');
            for (int i = 0; i < slots.length; ++i) {
                String name;
                if (p.kind == Obj.MAP)
                    name = keys[i].string() != null ? keys[i].string().text : Format.value(keys[i]);
                else
                    name = n.type != null && i < n.type.fields.length ? n.type.fields[i] : Integer.toString(i);
                field(i == 0, name, slots[i], out, indent, depth, active);
            }
            if (slots.length > 0)
                Json.line(out, indent, depth);
            out.append('}');
            break;
        case Obj.RESULT:
            out.append('{');
            field(true, slots[0].n != 0 ? "ok" : "error", slots[1], out, indent, depth, active);
            Json.line(out, indent, depth);
            out.append('}');
            break;
        case Obj.ERROR:
            out.append("{\"type\":").append(Json.quote(Text.shownType(((Node.Rare) p).errorType)))
                .append(",\"message\":").append(Json.quote(p.text)).append('}');
            break;
        default:
            throw new Fail("this value cannot be encoded as JSON", "JsonError");
        }
        active.remove(p);
    }
    /** Encodes the value in slot 0 of `box`; indent > 0 pretty-prints. */
    public static Obj fw_json_encode(Frame f, Object box, long indent) throws Fail {
        return Core.string(f, encode(Core.boxed(box), (int) Math.max(0, Math.min(indent, 16))));
    }
    public static Obj fw_toml_parse(Frame f, Object text) throws Fail {
        return json(f, new Toml(Core.text(text)).run());
    }
    public static Obj fw_yaml_parse(Frame f, Object text) throws Fail {
        return json(f, new Yaml(Core.text(text)).run());
    }
    public static Obj fw_html_parse(Frame f, Object text) throws Fail {
        return new Html(Core.text(text), f).run();
    }

    // HTML ----------------------------------------------------------------------------------------
    private static final Map<String, Integer> ENTITIES = new java.util.HashMap<>();
    static {
        String[] names = {"amp", "lt", "gt", "quot", "apos", "nbsp", "copy", "reg", "trade", "hellip", "mdash",
            "ndash", "lsquo", "rsquo", "ldquo", "rdquo", "laquo", "raquo", "bull", "middot", "deg", "times",
            "divide", "euro", "pound", "yen", "cent", "sect", "para", "plusmn", "frac12", "larr", "rarr", "uarr",
            "darr", "hearts", "shy", "zwj", "zwnj", "ensp", "emsp", "thinsp"};
        int[] values = {'&', '<', '>', '"', '\'', 0xa0, 0xa9, 0xae, 0x2122, 0x2026, 0x2014, 0x2013, 0x2018,
            0x2019, 0x201c, 0x201d, 0xab, 0xbb, 0x2022, 0xb7, 0xb0, 0xd7, 0xf7, 0x20ac, 0xa3, 0xa5, 0xa2, 0xa7,
            0xb6, 0xb1, 0xbd, 0x2190, 0x2192, 0x2191, 0x2193, 0x2665, 0xad, 0x200d, 0x200c, 0x2002, 0x2003, 0x2009};
        for (int i = 0; i < names.length; ++i)
            ENTITIES.put(names[i], values[i]);
    }
    static String entities(String text) {
        if (text.indexOf('&') < 0)
            return text;
        StringBuilder out = new StringBuilder();
        for (int i = 0; i < text.length(); ++i) {
            int end;
            if (text.charAt(i) != '&' || (end = text.indexOf(';', i)) < 0 || end - i > 32) {
                out.append(text.charAt(i));
                continue;
            }
            String name = text.substring(i + 1, end);
            int value = -1;
            if (name.startsWith("#")) {
                boolean hex = name.startsWith("x", 1) || name.startsWith("X", 1);
                String digits = name.substring(hex ? 2 : 1);
                long n = digits.isEmpty() ? -1 : 0;
                for (int k = 0; k < digits.length() && n >= 0; ++k) {
                    int d = Text.hexDigit(digits.charAt(k));
                    n = d < 0 || (!hex && d > 9) || n > 0x10ffff ? -1 : n * (hex ? 16 : 10) + d;
                }
                if (n > 0 && Text.validScalar(n))
                    value = (int) n;
            } else
                value = ENTITIES.getOrDefault(name, -1);
            if (value < 0)
                out.append('&');
            else {
                Text.append(out, value);
                i = end;
            }
        }
        return out.toString();
    }
    private static final class Html {
        private static final Set<String> VOID = Set.of("area", "base", "br", "col", "embed", "hr", "img", "input",
            "link", "meta", "param", "source", "track", "wbr");
        /** Tags whose start closes an open p. */
        private static final Set<String> BLOCKS = Set.of("address", "article", "aside", "blockquote", "details",
            "div", "dl", "fieldset", "figcaption", "figure", "footer", "form", "h1", "h2", "h3", "h4", "h5", "h6",
            "header", "hr", "main", "nav", "ol", "p", "pre", "section", "table", "ul");
        private static final Set<String> STRUCTURAL = Set.of("", "html", "head", "table", "thead", "tbody", "tfoot",
            "tr", "ul", "ol", "select", "dl");
        private static final Set<String> RAW = Set.of("script", "style", "textarea", "title");
        final String s;
        final Frame frame;
        final ArrayList<Node.Element> stack = new ArrayList<>(); // open elements; the first is the fragment
        Html(String s, Frame frame) {
            this.s = s;
            this.frame = frame;
        }
        Node.Element top() {
            return stack.get(stack.size() - 1);
        }
        boolean top(String tag) {
            return stack.size() > 1 && top().text.equals(tag);
        }
        void pop() {
            stack.remove(stack.size() - 1);
        }
        static boolean space(char c) {
            return c == ' ' || (c >= 9 && c <= 13);
        }
        void text(String raw) {
            if (raw.isEmpty() || (STRUCTURAL.contains(top().text) && Dom.words(raw).isEmpty()))
                return;
            Vec children = top().slots;
            if (children.size > 0 && children.ref(children.size - 1) instanceof Str)
                ((Str) children.ref(children.size - 1)).append(entities(raw));
            else
                Dom.child(top(), Core.string(frame, entities(raw)));
        }
        int open(String tag) {
            for (int k = stack.size() - 1; k > 0; --k)
                if (stack.get(k).text.equals(tag))
                    return k;
            return -1;
        }
        void close(String tag) {
            int k = open(tag);
            if (k > 0)
                stack.subList(k, stack.size()).clear();
        }
        void implied(String tag) {
            if (BLOCKS.contains(tag))
                close("p");
            if (tag.equals("li") && top("li"))
                pop();
            if ((tag.equals("dt") || tag.equals("dd")) && (top("dt") || top("dd")))
                pop();
            if (tag.equals("option") && top("option"))
                pop();
            if (tag.equals("tr") && open("tr") > 0) {
                while (top("td") || top("th"))
                    pop();
                if (top("tr"))
                    pop();
            }
            if ((tag.equals("td") || tag.equals("th")) && (top("td") || top("th")))
                pop();
        }
        private int after(String what, int from) {
            int end = s.indexOf(what, from);
            return end < 0 ? s.length() : end + what.length();
        }
        Node run() {
            var root = Core.own(frame, new Node.Element(""));
            stack.add(root);
            int start = 0, n = s.length();
            for (int i = 0; i < n;) {
                char next = i + 1 < n ? s.charAt(i + 1) : 0;
                if (s.charAt(i) != '<') {
                    ++i;
                    continue;
                }
                if (next == '!' || next == '?') {
                    text(s.substring(start, i));
                    start = i = s.startsWith("<!--", i) ? after("-->", i + 4) : after(">", i);
                    continue;
                }
                boolean closing = next == '/';
                int p = i + (closing ? 2 : 1), name = p;
                if (p >= n || !((s.charAt(p) | 32) >= 'a' && (s.charAt(p) | 32) <= 'z')) {
                    ++i; // a literal '<'
                    continue;
                }
                text(s.substring(start, i));
                while (p < n && !space(s.charAt(p)) && s.charAt(p) != '>' && s.charAt(p) != '/')
                    ++p;
                String tag = Dom.lower(s.substring(name, p));
                if (closing) {
                    start = i = after(">", p);
                    if (tag.equals("p") && open("p") < 0) // </p> alone is an empty <p>
                        Dom.child(top(), Core.own(frame, new Node.Element("p")));
                    else
                        close(tag);
                    continue;
                }
                implied(tag);
                var element = Core.own(frame, new Node.Element(tag));
                boolean[] self = {false};
                p = attributes(element, p, self);
                start = i = Math.min(p + 1, n);
                Dom.child(top(), element);
                if (VOID.contains(tag) || self[0])
                    continue;
                if (RAW.contains(tag)) {
                    // Raw text runs to the matching end tag, whatever its case.
                    int end = s.indexOf("</", i);
                    while (end >= 0 && !s.regionMatches(true, end + 2, tag, 0, tag.length()))
                        end = s.indexOf("</", end + 2);
                    if (end < 0)
                        end = n;
                    String content = s.substring(i, end);
                    if (!content.isEmpty())
                        Dom.child(element, Core.string(frame, tag.equals("script") || tag.equals("style") ? content
                                                                  : entities(content)));
                    start = i = after(">", end);
                    continue;
                }
                stack.add(element);
            }
            text(s.substring(start));
            return root;
        }
        /** name, name=value, name="value", name='value'; returns where the tag ends. */
        private int attributes(Node.Element element, int p, boolean[] self) {
            int n = s.length();
            while (p < n && s.charAt(p) != '>') {
                if (space(s.charAt(p))) {
                    ++p;
                    continue;
                }
                if (s.charAt(p) == '/') {
                    self[0] = p + 1 < n && s.charAt(p + 1) == '>';
                    ++p;
                    continue;
                }
                int a = p;
                while (p < n && !space(s.charAt(p)) && s.charAt(p) != '=' && s.charAt(p) != '>' && !s.startsWith("/>", p))
                    ++p;
                String name = Dom.lower(s.substring(a, p)), value = "";
                while (p < n && space(s.charAt(p)))
                    ++p;
                if (p < n && s.charAt(p) == '=') {
                    ++p;
                    while (p < n && space(s.charAt(p)))
                        ++p;
                    if (p < n && (s.charAt(p) == '"' || s.charAt(p) == '\'')) {
                        int end = s.indexOf(s.charAt(p), p + 1);
                        if (end < 0)
                            end = n;
                        value = s.substring(p + 1, end);
                        p = Math.min(end + 1, n);
                    } else {
                        int v = p;
                        while (p < n && !space(s.charAt(p)) && s.charAt(p) != '>')
                            ++p;
                        value = s.substring(v, p);
                    }
                }
                if (!name.isEmpty() && element.attribute(name) == null)
                    element.attribute(name, entities(value));
            }
            return p;
        }
    }
    static List<String> names(Table t) {
        var out = new ArrayList<String>();
        for (int i = 0; i < t.keys.size; ++i)
            out.add(((Obj) t.keys.ref(i)).text);
        return out;
    }
}
