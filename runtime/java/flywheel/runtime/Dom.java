package flywheel.runtime;

import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.IdentityHashMap;
import java.util.List;
import java.util.Set;

/** Markup: building, rendering, querying, and changing element trees. */
public final class Dom {
    private Dom() {}
    private static final Set<String> VOID = Set.of("area", "base", "br", "col", "embed", "hr", "img", "input",
        "link", "meta", "param", "source", "track", "wbr");

    static void escape(String s, StringBuilder out) {
        for (int i = 0; i < s.length(); ++i) {
            char c = s.charAt(i);
            switch (c) {
            case '&':
                out.append("&amp;");
                break;
            case '<':
                out.append("&lt;");
                break;
            case '>':
                out.append("&gt;");
                break;
            case '"':
                out.append("&quot;");
                break;
            case '\'':
                out.append("&#39;");
                break;
            default:
                out.append(c);
            }
        }
    }
    static void render(Object o, StringBuilder out) {
        if (o == null)
            return;
        if (o instanceof Str) {
            escape(((Str) o).text, out);
            return;
        }
        if (!(o instanceof Node.Element))
            throw new Fail("expected markup node");
        var p = (Node.Element) o;
        boolean fragment = p.text.isEmpty();
        if (!fragment) {
            out.append('<').append(p.text);
            for (int i = 0; i < p.attributes.size(); i += 2) {
                out.append(' ').append(p.attributes.get(i)).append("=\"");
                escape(p.attributes.get(i + 1), out);
                out.append('"');
            }
            out.append('>');
        }
        for (int i = 0; i < p.slots.size; ++i)
            render(p.slots.ref(i), out);
        if (!fragment && !VOID.contains(p.text))
            out.append("</").append(p.text).append('>');
    }
    public static Obj fw_element(Frame f, Object tag) {
        return Core.own(f, new Node.Element(((Obj) tag).text));
    }
    static void child(Node.Element p, Object child) {
        Core.retain(child);
        p.slots.addRef(child);
        link(p, child);
    }
    public static void fw_child(Object p, Object child) throws Fail {
        child(element(p), child);
    }
    public static void fw_attribute(Object p, Object name, Object value) throws Fail {
        var e = element(p);
        e.attributes.add(Core.text(name));
        e.attributes.add(Core.text(value));
    }
    public static Obj fw_render(Frame f, Object p) throws Fail {
        StringBuilder out = new StringBuilder();
        render(p, out);
        return Core.string(f, out);
    }
    public static Obj fw_tag(Frame f, Object p) {
        return Core.string(f, ((Obj) p).text);
    }

    private static Node.Element element(Object o) {
        if (!(o instanceof Node.Element))
            throw new Fail("DOM operation requires a non-null element or fragment");
        return (Node.Element) o;
    }
    private static Node.Element named(Object o) {
        var e = element(o);
        if (e.text.isEmpty())
            throw new Fail("fragments do not have attributes");
        return e;
    }
    static String lower(String s) {
        for (int i = 0; i < s.length(); ++i)
            if (s.charAt(i) >= 'A' && s.charAt(i) <= 'Z') {
                char[] c = s.toCharArray();
                for (; i < c.length; ++i)
                    if (c[i] >= 'A' && c[i] <= 'Z')
                        c[i] += 32;
                return new String(c);
            }
        return s;
    }
    static boolean space(char c) {
        return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f';
    }
    static List<String> words(String text) {
        var out = new ArrayList<String>();
        for (int i = 0; i < text.length();) {
            while (i < text.length() && space(text.charAt(i)))
                ++i;
            int begin = i;
            while (i < text.length() && !space(text.charAt(i)))
                ++i;
            if (i > begin)
                out.add(text.substring(begin, i));
        }
        return out;
    }
    private static String attributeName(String text) {
        if (text.isEmpty())
            throw new Fail("attribute name cannot be empty");
        for (int i = 0; i < text.length(); ++i) {
            char c = text.charAt(i);
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || Text.digit(c) || "_-:.".indexOf(c) >= 0))
                throw new Fail("invalid attribute name");
        }
        return lower(text);
    }

    // Selectors -----------------------------------------------------------------------------------
    private static final class Pseudo {
        String name;
        long a, b; // an+b
        List<List<Step>> negated;
    }
    private static final class Step {
        String tag = "";
        List<String> ids = new ArrayList<>(), classes = new ArrayList<>();
        List<String[]> attributes = new ArrayList<>(); // name, operator, value
        List<Pseudo> pseudos = new ArrayList<>();
        char relation; // ' ' descendant, '>' child, '+' next sibling, '~' later sibling
    }
    private static final class Selector {
        private static final Set<String> PLAIN = Set.of("first-child", "last-child", "only-child", "first-of-type",
            "last-of-type", "only-of-type", "empty", "checked", "disabled", "enabled");
        private static final Set<String> FUNCTIONAL = Set.of("nth-child", "nth-last-child", "nth-of-type", "not");
        final String text;
        int at;
        Selector(String text) {
            this.text = text;
        }
        Fail error(String message) {
            return new Fail("invalid selector at byte " + at + ": " + message, "SelectorError");
        }
        boolean more() {
            return at < text.length();
        }
        char peek() {
            return text.charAt(at);
        }
        boolean space() {
            int before = at;
            while (more() && Dom.space(peek()))
                ++at;
            return before != at;
        }
        static boolean name(char c) {
            return c >= 128 || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || Text.digit(c) || c == '_' || c == '-';
        }
        String identifier(boolean attribute) {
            int begin = at;
            while (more() && (name(peek()) || (attribute && (peek() == ':' || peek() == '.'))))
                ++at;
            if (begin == at)
                throw error("expected a name");
            return text.substring(begin, at);
        }
        Step compound() {
            Step out = new Step();
            boolean found = false;
            if (more() && peek() == '*') {
                out.tag = "*";
                ++at;
                found = true;
            } else if (more() && name(peek())) {
                out.tag = lower(identifier(false));
                found = true;
            }
            for (; more(); found = true) {
                char c = peek();
                if (c == '.' || c == '#') {
                    ++at;
                    (c == '.' ? out.classes : out.ids).add(identifier(false));
                } else if (c == '[') {
                    ++at;
                    out.attributes.add(attribute());
                } else if (c == ':') {
                    ++at;
                    out.pseudos.add(pseudo());
                } else
                    break;
            }
            if (!found)
                throw error("expected tag, class, ID, or attribute selector");
            return out;
        }
        private String[] attribute() {
            space();
            String name = lower(identifier(true)), op = "";
            StringBuilder value = new StringBuilder();
            space();
            if (more() && peek() != ']') {
                if (peek() == '=') {
                    op = "=";
                    ++at;
                } else if (at + 1 < text.length() && "~^$*|".indexOf(peek()) >= 0 && text.charAt(at + 1) == '=') {
                    op = text.substring(at, at + 2);
                    at += 2;
                } else
                    throw error("unsupported attribute operator");
                space();
                if (more() && (peek() == '\'' || peek() == '"')) {
                    char quote = text.charAt(at++);
                    boolean closed = false;
                    while (more()) {
                        char v = text.charAt(at++);
                        if (v == quote) {
                            closed = true;
                            break;
                        }
                        if (v == '\\') {
                            if (!more())
                                throw error("unfinished escape");
                            v = text.charAt(at++);
                        }
                        value.append(v);
                    }
                    if (!closed)
                        throw error("unclosed attribute string");
                } else
                    value.append(identifier(false));
                space();
            }
            if (!more() || text.charAt(at++) != ']')
                throw error("expected closing ]");
            return new String[] {name, op, value.toString()};
        }
        private long number(String digits, long fallback) {
            if (digits.isEmpty() || digits.equals("+"))
                return fallback;
            if (digits.equals("-"))
                return -fallback;
            Long v = Text.parseInt(digits.charAt(0) == '+' ? digits.substring(1) : digits);
            if (v == null)
                throw error("invalid an+b expression");
            return v;
        }
        private void nth(Pseudo out) {
            space();
            int begin = at;
            while (more() && peek() != ')')
                ++at;
            StringBuilder plain = new StringBuilder();
            for (int i = begin; i < at; ++i)
                if (!Dom.space(text.charAt(i)))
                    plain.append(text.charAt(i));
            String expression = lower(plain.toString());
            if (expression.equals("odd") || expression.equals("even")) {
                out.a = 2;
                out.b = expression.equals("odd") ? 1 : 0;
                return;
            }
            int n = expression.indexOf('n');
            if (n < 0) {
                out.b = number(expression, 0);
                if (expression.isEmpty())
                    throw error("expected an+b expression");
                return;
            }
            out.a = number(expression.substring(0, n), 1);
            out.b = number(expression.substring(n + 1), 0);
        }
        private Pseudo pseudo() {
            Pseudo out = new Pseudo();
            out.name = lower(identifier(false));
            if (PLAIN.contains(out.name))
                return out;
            if (!FUNCTIONAL.contains(out.name))
                throw error("unsupported pseudo-class ':" + out.name + "'");
            if (!more() || text.charAt(at++) != '(')
                throw error("expected '(' after :" + out.name);
            if (out.name.equals("not")) {
                int depth = 1, begin = at;
                while (more() && depth > 0) {
                    if (peek() == '(')
                        ++depth;
                    else if (peek() == ')')
                        --depth;
                    ++at;
                }
                if (depth > 0)
                    throw error("expected ')'");
                out.negated = new Selector(text.substring(begin, at - 1)).parse();
                return out;
            }
            nth(out);
            if (!more() || text.charAt(at++) != ')')
                throw error("expected ')'");
            return out;
        }
        List<List<Step>> parse() {
            var groups = new ArrayList<List<Step>>();
            space();
            if (!more())
                throw error("selector cannot be empty");
            for (;;) {
                var group = new ArrayList<Step>();
                char relation = ' ';
                for (;;) {
                    Step step = compound();
                    step.relation = relation;
                    group.add(step);
                    boolean separated = space();
                    if (!more() || peek() == ',')
                        break;
                    if (peek() == '>' || peek() == '+' || peek() == '~') {
                        relation = text.charAt(at++);
                        space();
                    } else if (separated && peek() != '\\')
                        relation = ' ';
                    else
                        throw error("unsupported selector syntax");
                }
                groups.add(group);
                if (!more())
                    return groups;
                ++at;
                space();
                if (!more())
                    throw error("empty selector group");
            }
        }
    }
    private static boolean nth(long a, long b, long position) {
        if (a == 0)
            return position == b;
        long difference = position - b;
        return difference % a == 0 && difference / a >= 0;
    }
    private static boolean matches(Node.Element node, Step s, Node.Element parent) {
        if (node.text.isEmpty() || (!s.tag.isEmpty() && !s.tag.equals("*") && !lower(node.text).equals(s.tag)))
            return false;
        String id = node.attribute("id");
        for (String required : s.ids)
            if (!required.equals(id))
                return false;
        String classes = node.attribute("class");
        if (!s.classes.isEmpty() && (classes == null || !words(classes).containsAll(s.classes)))
            return false;
        for (String[] attr : s.attributes) {
            String value = node.attribute(attr[0]), want = attr[2];
            boolean ok;
            if (value == null)
                return false;
            switch (attr[1]) {
            case "=":
                ok = value.equals(want);
                break;
            case "~=":
                ok = !want.isEmpty() && words(value).contains(want);
                break;
            case "^=":
                ok = !want.isEmpty() && value.startsWith(want);
                break;
            case "$=":
                ok = !want.isEmpty() && value.endsWith(want);
                break;
            case "*=":
                ok = !want.isEmpty() && value.contains(want);
                break;
            case "|=":
                ok = value.equals(want) || value.startsWith(want + "-");
                break;
            default:
                ok = true;
            }
            if (!ok)
                return false;
        }
        for (Pseudo p : s.pseudos)
            if (!matches(node, p, parent))
                return false;
        return true;
    }
    private static boolean matches(Node.Element node, Pseudo p, Node.Element parent) {
        switch (p.name) {
        case "empty":
            for (int i = 0; i < node.slots.size; ++i) {
                Object c = node.slots.ref(i);
                if (c != null && !(c instanceof Str && ((Str) c).text.isEmpty()))
                    return false;
            }
            return true;
        case "checked":
        case "disabled":
            return node.attribute(p.name) != null;
        case "enabled":
            return node.attribute("disabled") == null;
        case "not":
            for (var group : p.negated)
                if (matches(node, List.of(), 0, parent, group, group.size() - 1))
                    return false;
            return true;
        default:
        }
        var siblings = elementChildren(parent);
        if (p.name.contains("of-type"))
            siblings.removeIf(s -> !s.text.equals(node.text));
        int index = siblings.indexOf(node) + 1, count = siblings.size();
        if (index == 0)
            return false;
        switch (p.name) {
        case "first-child":
        case "first-of-type":
            return index == 1;
        case "last-child":
        case "last-of-type":
            return index == count;
        case "only-child":
        case "only-of-type":
            return count == 1;
        case "nth-child":
        case "nth-of-type":
            return nth(p.a, p.b, index);
        default:
            return nth(p.a, p.b, count - index + 1);
        }
    }
    /**
     * `chain` holds the named ancestors of `node` (outermost first) up to `depth`; the parent is
     * chain[depth - 1], or `root` (possibly a fragment) at the top.
     */
    private static boolean matches(Node.Element node, List<Node.Element> chain, int depth, Node.Element root,
                                   List<Step> group, int step) {
        Node.Element parent = depth > 0 ? chain.get(depth - 1) : root;
        if (!matches(node, group.get(step), parent))
            return false;
        if (step == 0)
            return true;
        char relation = group.get(step).relation;
        if (relation == '>')
            return depth > 0 && matches(chain.get(depth - 1), chain, depth - 1, root, group, step - 1);
        if (relation == ' ') {
            for (int d = depth; d > 0; --d)
                if (matches(chain.get(d - 1), chain, d - 1, root, group, step - 1))
                    return true;
            return false;
        }
        var siblings = elementChildren(parent);
        int at = siblings.indexOf(node);
        for (int i = relation == '~' ? 0 : Math.max(0, at - 1); i < at; ++i)
            if (matches(siblings.get(i), chain, depth, root, group, step - 1))
                return true;
        return false;
    }

    // Trees ---------------------------------------------------------------------------------------
    private interface Visitor {
        /** Returns false to stop. */
        boolean visit(Node.Element node, List<Node.Element> ancestors);
    }
    private static final class Walk {
        final Set<Object> active = Collections.newSetFromMap(new IdentityHashMap<>());
        final List<Node.Element> ancestors = new ArrayList<>();
        final Visitor visitor;
        final Object root;
        int visits;
        Walk(Object root, Visitor visitor) {
            this.root = root;
            this.visitor = visitor;
        }
        boolean walk(Object o, int depth) {
            if (!(o instanceof Node.Element))
                return true;
            var node = (Node.Element) o;
            if (depth > 256 || ++visits > 1000000)
                throw new Fail("DOM traversal limit exceeded");
            if (!active.add(node))
                throw new Fail("cyclic markup tree");
            boolean named = !node.text.isEmpty();
            if (node != root && named && !visitor.visit(node, ancestors))
                return false;
            if (named)
                ancestors.add(node);
            for (int i = 0; i < node.slots.size; ++i)
                if (!walk(node.slots.ref(i), depth + 1))
                    return false;
            if (named)
                ancestors.remove(ancestors.size() - 1);
            active.remove(node);
            return true;
        }
    }
    private static void children(Node.Element node, List<Node.Element> out, int depth) {
        if (depth > 256)
            throw new Fail("DOM child nesting exceeds 256");
        for (int i = 0; i < node.slots.size; ++i)
            if (node.slots.ref(i) instanceof Node.Element) {
                var child = (Node.Element) node.slots.ref(i);
                if (child.text.isEmpty())
                    children(child, out, depth + 1);
                else
                    out.add(child);
            }
    }
    private static List<Node.Element> elementChildren(Node.Element parent) {
        var out = new ArrayList<Node.Element>();
        if (parent != null)
            children(parent, out, 0);
        return out;
    }
    private static void text(Object o, StringBuilder out, int depth) {
        if (depth > 256)
            throw new Fail("DOM text nesting exceeds 256");
        if (o == null)
            return;
        if (o instanceof Str) {
            out.append(((Str) o).text);
            return;
        }
        if (!(o instanceof Node.Element))
            throw new Fail("invalid markup child");
        Vec v = ((Node) o).slots;
        for (int i = 0; i < v.size; ++i)
            text(v.ref(i), out, depth + 1);
    }
    private static Node.Element container(Object o) {
        var e = element(o);
        if (VOID.contains(e.text))
            throw new Fail("void HTML elements cannot have children");
        return e;
    }
    private static boolean contains(Object o, Object target, Set<Object> visited, int depth) {
        if (o == target)
            return true;
        if (!(o instanceof Node.Element) || !visited.add(o))
            return false;
        if (depth > 256)
            throw new Fail("DOM nesting exceeds 256");
        Vec v = ((Node) o).slots;
        for (int i = 0; i < v.size; ++i)
            if (contains(v.ref(i), target, visited, depth + 1))
                return true;
        return false;
    }
    private static boolean remove(Node.Element root, Object child, int depth) {
        if (depth > 256)
            throw new Fail("DOM nesting exceeds 256");
        for (int i = 0; i < root.slots.size; ++i) {
            Object o = root.slots.ref(i);
            if (o == child) {
                if (child instanceof Node.Element && ((Node.Element) child).parent == root)
                    ((Node.Element) child).parent = null;
                Core.release(root.slots.remove(i).o);
                return true;
            }
            if (o instanceof Node.Element && ((Node.Element) o).text.isEmpty() && remove((Node.Element) o, child, depth + 1))
                return true;
        }
        return false;
    }
    /** Children point back to their most recent parent. */
    static void link(Node.Element parent, Object child) {
        if (child instanceof Node.Element)
            ((Node.Element) child).parent = parent;
    }
    private static Node.Element parent(Node.Element node) {
        var parent = node.parent;
        if (parent != null)
            // A stale link (the child was removed or moved elsewhere) is ignored.
            for (int i = 0; i < parent.slots.size; ++i)
                if (parent.slots.ref(i) == node)
                    return parent;
        return null;
    }
    /** Named ancestors, outermost first; the outermost fragment is kept as the root context. */
    private static List<Node.Element> chain(Node.Element node) {
        var out = new ArrayList<Node.Element>();
        Set<Object> seen = Collections.newSetFromMap(new IdentityHashMap<>());
        seen.add(node);
        for (var p = parent(node); p != null && seen.add(p); p = parent(p))
            if (!p.text.isEmpty() || parent(p) == null)
                out.add(0, p);
        return out;
    }
    private static Node.Element copy(Frame f, Node.Element node, boolean deep, int depth) {
        if (depth > 256)
            throw new Fail("DOM clone nesting exceeds 256");
        var out = Core.own(f, new Node.Element(node.text));
        out.attributes = new ArrayList<>(node.attributes);
        if (node.events != null)
            for (var e : node.events)
                event(out, e.name, e.handler, e.arity);
        if (deep)
            for (int i = 0; i < node.slots.size; ++i) {
                Object child = node.slots.ref(i);
                Object copied = child instanceof Node.Element ? copy(f, (Node.Element) child, true, depth + 1) : child;
                Core.retain(copied);
                out.slots.addRef(copied);
            }
        return out;
    }
    private static void event(Node.Element node, String name, Object handler, int arity) {
        Core.retain(handler);
        if (node.events == null)
            node.events = new ArrayList<>(1);
        for (var e : node.events)
            if (e.name.equals(name)) {
                Core.release(e.handler);
                e.handler = handler;
                e.arity = arity;
                return;
            }
        var e = new Node.Event();
        e.name = name;
        e.handler = handler;
        e.arity = arity;
        node.events.add(e);
    }

    // Generated code ------------------------------------------------------------------------------
    private static boolean any(Node.Element node, List<List<Step>> groups, List<Node.Element> chain, Node.Element root) {
        for (var group : groups)
            if (matches(node, chain, chain.size(), root, group, group.size() - 1))
                return true;
        return false;
    }
    public static Object fw_dom_query(Frame f, Object root, Object selector, long all) throws Fail {
        var groups = new Selector(Core.text(selector)).parse();
        var found = new ArrayList<Node.Element>();
        Set<Object> seen = Collections.newSetFromMap(new IdentityHashMap<>());
        var top = element(root);
        new Walk(top, (node, ancestors) -> {
            if (any(node, groups, ancestors, top) && seen.add(node))
                found.add(node);
            return true;
        }).walk(top, 0);
        if (all == 0)
            return found.isEmpty() ? null : Core.fw_keep(f, found.get(0));
        return elements(f, found);
    }
    private static Obj elements(Frame f, List<Node.Element> found) {
        Node out = Core.node(f, Obj.ARRAY);
        for (var e : found) {
            Core.retain(e);
            out.slots.addRef(e);
        }
        return out;
    }
    public static Object fw_dom_get_by_id(Frame f, Object root, Object id) throws Fail {
        String wanted = Core.text(id);
        Node.Element[] found = {null};
        new Walk(element(root), (node, ancestors) -> {
            if (found[0] == null && wanted.equals(node.attribute("id")))
                found[0] = node;
            return true;
        }).walk(root, 0);
        return Core.fw_keep(f, found[0]);
    }
    public static long fw_dom_matches(Object root, Object selector) throws Fail {
        var node = element(root);
        var groups = new Selector(Core.text(selector)).parse();
        var chain = chain(node);
        return any(node, groups, chain, chain.isEmpty() ? null : chain.get(0)) ? 1 : 0;
    }
    public static Object fw_dom_closest(Frame f, Object start, Object selector) throws Fail {
        var node = element(start);
        var groups = new Selector(Core.text(selector)).parse();
        Set<Object> seen = Collections.newSetFromMap(new IdentityHashMap<>());
        for (; node != null && seen.add(node); node = parent(node)) {
            if (node.text.isEmpty())
                continue;
            var chain = chain(node);
            if (any(node, groups, chain, chain.isEmpty() ? null : chain.get(0)))
                return Core.fw_keep(f, node);
        }
        return null;
    }
    public static Obj fw_dom_children(Frame f, Object root) throws Fail {
        return elements(f, elementChildren(element(root)));
    }
    public static Obj fw_dom_text(Frame f, Object root, long mode) throws Fail {
        var e = element(root);
        StringBuilder out = new StringBuilder();
        if (mode == 0)
            text(e, out, 0);
        else if (mode == 1)
            for (int i = 0; i < e.slots.size; ++i)
                render(e.slots.ref(i), out);
        else if (mode == 2)
            render(e, out);
        else {
            String value = named(e).attribute(mode == 3 ? "id" : "class");
            if (value != null)
                out.append(value);
        }
        return Core.string(f, out);
    }
    public static Object fw_dom_get_attribute(Frame f, Object root, Object name) throws Fail {
        String value = named(root).attribute(attributeName(Core.text(name)));
        return value == null ? null : Core.string(f, value);
    }
    public static long fw_dom_has_attribute(Object root, Object name) throws Fail {
        return named(root).attribute(attributeName(Core.text(name))) != null ? 1 : 0;
    }
    public static void fw_dom_set_attribute(Object root, Object name, Object value) throws Fail {
        named(root).attribute(attributeName(Core.text(name)), Core.text(value));
    }
    public static long fw_dom_remove_attribute(Object root, Object name) throws Fail {
        String key = attributeName(Core.text(name));
        var attributes = named(root).attributes;
        for (int i = 0; i < attributes.size(); i += 2)
            if (attributes.get(i).equals(key)) {
                attributes.remove(i);
                attributes.remove(i);
                return 1;
            }
        return 0;
    }
    public static void fw_dom_set_text(Object root, Object text) throws Fail {
        var e = container(root);
        Vec old = e.slots;
        Core.retain(text);
        e.slots = new Vec();
        e.slots.addRef(text);
        old.releaseAll();
    }
    public static void fw_dom_append(Object root, Object child, long prepend) throws Fail {
        var e = container(root);
        if (!(child instanceof Node.Element) && !(child instanceof Str))
            throw new Fail("append requires markup or text");
        if (contains(child, root, Collections.newSetFromMap(new IdentityHashMap<>()), 0))
            throw new Fail("markup insertion would create a cycle");
        Core.retain(child);
        if (prepend != 0) {
            e.slots.insert(0);
            e.slots.setRef(0, child);
        } else
            e.slots.addRef(child);
        link(e, child);
    }
    public static long fw_dom_remove_child(Object root, Object child) throws Fail {
        return remove(element(root), child, 0) ? 1 : 0;
    }
    public static Obj fw_dom_attributes(Frame f, Object root) throws Fail {
        var attributes = named(root).attributes;
        Table out = Table.strings(f);
        for (int i = 0; i < attributes.size(); i += 2)
            out.put(attributes.get(i), Slot.of(Core.string(f, attributes.get(i + 1))));
        return out;
    }
    public static void fw_dom_clear(Object root) throws Fail {
        var e = element(root);
        Vec old = e.slots;
        e.slots = new Vec();
        old.releaseAll();
    }
    /** 0 parent, 1 next element sibling, 2 previous element sibling (null when there is none). */
    public static Object fw_dom_relative(Frame f, Object o, long which) throws Fail {
        var node = element(o);
        var parent = parent(node);
        Node.Element found = null;
        if (which == 0)
            found = parent;
        else if (parent != null) {
            // Siblings are element children of the nearest named ancestor (fragments flatten).
            var context = parent;
            while (context.text.isEmpty() && parent(context) != null)
                context = parent(context);
            var siblings = elementChildren(context);
            int at = siblings.indexOf(node);
            if (at >= 0) {
                at += which == 1 ? 1 : -1;
                if (at >= 0 && at < siblings.size())
                    found = siblings.get(at);
            }
        }
        return Core.fw_keep(f, found);
    }
    /** An event attribute (onclick={...}); a function of one parameter gets the target's value. */
    public static void fw_element_event(Object root, Object name, Object closure, long arity) throws Fail {
        event(named(root), Core.text(name), closure, (int) arity);
    }
    public static Obj fw_dom_clone(Frame f, Object root, long deep) throws Fail {
        return copy(f, element(root), deep != 0, 0);
    }
    /** 0 has, 1 add, 2 remove, 3 toggle. */
    public static long fw_dom_class(Object root, Object token, long operation) throws Fail {
        var e = named(root);
        String name = Core.text(token);
        if (name.isEmpty() || name.chars().anyMatch(c -> space((char) c)))
            throw new Fail("class token must be non-empty and contain no whitespace");
        String value = e.attribute("class");
        var classes = value == null ? new ArrayList<String>() : words(value);
        boolean present = classes.contains(name);
        if (operation == 0)
            return present ? 1 : 0;
        if (operation == 2 || (operation == 3 && present))
            classes.removeAll(Arrays.asList(name));
        else if (!present)
            classes.add(name);
        e.attribute("class", String.join(" ", classes));
        return (operation == 2) == present ? 1 : 0;
    }
}
