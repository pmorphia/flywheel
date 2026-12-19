package flywheel.runtime;

import java.lang.invoke.MethodHandle;
import java.util.ArrayList;
import java.util.Collections;
import java.util.HashMap;
import java.util.IdentityHashMap;
import java.util.List;
import java.util.Set;

/** Values as text, and explicit conversions between collection types. */
public final class Format {
    private Format() {}

    private static final HashMap<Long, String[]> enums = new HashMap<>();
    private static final HashMap<String, String[]> quantities = new HashMap<>();
    private static final HashMap<String, MethodHandle> hooks = new HashMap<>();

    public static void fw_enum_register(long id, String names) {
        synchronized (enums) {
            enums.put(id, names.split(",", -1));
        }
    }
    public static void fw_quantity_register(String id, String units) {
        synchronized (quantities) {
            quantities.put(id, units.split(",", -1));
        }
    }
    /** A class's to_string: how its instances print inside collections. */
    public static void fw_register_text(String id, MethodHandle code) {
        synchronized (hooks) {
            hooks.put(id, code);
        }
    }
    static String enumName(long id, long value) {
        String[] names;
        synchronized (enums) {
            names = enums.get(id);
        }
        return names == null || value < 0 || value >= names.length ? Long.toString(value) : names[(int) value];
    }
    public static long fw_enum_index(String names, Obj text) {
        String[] all = names.split(",", -1);
        for (int i = 0; i < all.length; ++i)
            if (all[i].equals(text.text))
                return i;
        return -1;
    }
    public static Obj fw_enum_name(Frame f, long id, long value) {
        return Core.string(f, enumName(id, value));
    }

    /** Objects being formatted, so that cycles end. */
    private static final class Active {
        final Set<Object> objects = Collections.newSetFromMap(new IdentityHashMap<>());
    }
    static String value(Slot s) {
        return slot(s, false, new Active(), 0);
    }
    static String object(Object o) {
        return object(o, false, new Active(), 0);
    }
    private static String slot(Slot s, boolean nested, Active active, int depth) {
        switch (s.base()) {
        case Slot.INT:
            return Long.toString(s.n);
        case Slot.UNSIGNED:
            return Long.toUnsignedString(s.n);
        case Slot.BOOL:
            return s.n != 0 ? "true" : "false";
        case Slot.REAL:
            return Text.real(s.real());
        case Slot.REF:
            return object(s.o, nested, active, depth);
        case Slot.ENUM:
            return enumName(s.kind >>> 8, s.n);
        case Slot.CHAR:
            return nested ? "'" + Text.of((int) s.n) + "'" : Text.of((int) s.n);
        default:
            throw new Fail("invalid value kind");
        }
    }
    private static String object(Object o, boolean nested, Active active, int depth) {
        if (o == null)
            return "null";
        if (depth > 256)
            throw new Fail("formatting nesting exceeds 256");
        if (!(o instanceof Obj))
            return Text.bytes(String.valueOf(o));
        Obj p = (Obj) o;
        switch (p.kind) {
        case Obj.STRING:
            return nested ? Json.quote(p.text) : p.text;
        case Obj.ELEMENT: {
            StringBuilder out = new StringBuilder();
            Dom.render(p, out);
            return out.toString();
        }
        case Obj.JSON:
            return ((Node.Rare) p).json.render();
        case Obj.CLOSURE:
            return "<function>";
        case Obj.RESOURCE:
            return "<" + p.text + ">";
        case Obj.BOX:
            return slot(Core.boxed(p), nested, active, depth + 1);
        case Obj.WEAK: {
            var link = ((Node.Rare) p).link;
            Obj target = link == null ? null : link.target;
            if (target == null)
                return "weak(null)";
            if (active.objects.contains(target))
                return "weak(<cycle>)";
            return "weak(" + object(target, true, active, depth + 1) + ")";
        }
        case Obj.ERROR:
            return nested ? Text.shownType(((Node.Rare) p).errorType) + "(" + Json.quote(p.text) + ")" : p.text;
        default:
        }
        if (!active.objects.add(p))
            return "<cycle>";
        try {
            return container((Node) p, active, depth);
        } finally {
            active.objects.remove(p);
        }
    }
    private static String container(Node p, Active active, int depth) {
        // Formatting reads copies, so nested values are formatted without holding this object's lock.
        Slot[] slots, keys = null;
        synchronized (p) {
            slots = Core.items(p);
            if (p instanceof Table) {
                keys = new Slot[((Table) p).keys.size];
                for (int i = 0; i < keys.length; ++i)
                    keys[i] = ((Table) p).keys.get(i);
            }
        }
        StringBuilder out = new StringBuilder();
        switch (p.kind) {
        case Obj.SET:
        case Obj.MAP:
            out.append('{');
            for (int i = 0; i < keys.length; ++i) {
                if (i > 0)
                    out.append(", ");
                out.append(slot(keys[i], true, active, depth + 1));
                if (p.kind == Obj.MAP)
                    out.append(": ").append(slot(slots[i], true, active, depth + 1));
            }
            return out.append('}').toString();
        case Obj.RESULT:
            return (slots[0].n != 0 ? "Result.ok(" : "Result.error(") + slot(slots[1], true, active, depth + 1) + ")";
        case Obj.INSTANCE: {
            String[] units;
            synchronized (quantities) {
                units = quantities.get(p.typeName());
            }
            if (units != null && slots.length == 2)
                return slot(slots[0], false, active, depth + 1) +
                       (slots[1].n >= 0 && slots[1].n < units.length ? units[(int) slots[1].n] : "");
            MethodHandle hook;
            synchronized (hooks) {
                hook = hooks.get(p.typeName());
            }
            if (hook != null) {
                // The class's own to_string; an error it raises stays pending for the caller.
                Object text;
                try {
                    text = (Object) hook.invokeExact((Object) p);
                } catch (Throwable t) {
                    throw Core.rethrow(t);
                }
                if (text == null)
                    return "";
                String s = ((Obj) text).text;
                Core.release(text);
                return s;
            }
            // Members of enums with data (Shape.Empty) print without parentheses when fieldless.
            if (slots.length == 0 && p.text.indexOf('.') >= 0 && p.text.indexOf('<') < 0)
                return p.text;
            out.append(p.text.isEmpty() ? "instance" : p.text).append('(');
            for (int i = 0; i < slots.length; ++i) {
                if (i > 0)
                    out.append(", ");
                if (p.type != null && i < p.type.fields.length)
                    out.append(p.type.fields[i]).append('=');
                out.append(slot(slots[i], true, active, depth + 1));
            }
            return out.append(')').toString();
        }
        default:
        }
        boolean tuple = p.kind == Obj.TUPLE;
        out.append(tuple ? '(' : '[');
        for (int i = 0; i < slots.length; ++i) {
            if (i > 0)
                out.append(", ");
            out.append(slot(slots[i], true, active, depth + 1));
        }
        if (tuple && slots.length == 1)
            out.append(',');
        return out.append(tuple ? ')' : ']').toString();
    }
    public static Obj fw_format(Frame f, Object value) throws Fail {
        return Core.string(f, object(value));
    }

    // Casts ---------------------------------------------------------------------------------------
    private enum Shape { SCALAR, ARRAY, TUPLE, FIXED, MAP, RESULT, NULLABLE }
    private static final class Type {
        Shape shape = Shape.SCALAR;
        String text;
        List<Type> parts = new ArrayList<>(2);

        boolean sequence() {
            return shape == Shape.ARRAY || shape == Shape.TUPLE || shape == Shape.FIXED;
        }
        Type item(int i) {
            return parts.get(shape == Shape.FIXED ? i : 0);
        }
        boolean integer() {
            return text.length() > 1 && (text.charAt(0) == 'i' || text.charAt(0) == 'u') && Text.digit(text.charAt(1));
        }
        boolean real() {
            return text.equals("float") || text.equals("double");
        }
        /** Nullable primitives hold present values in a one-slot Box. */
        boolean primitive() {
            return shape == Shape.SCALAR && (text.equals("bool") || text.equals("char") || real() || integer());
        }
    }
    private static List<String> split(String text) {
        var out = new ArrayList<String>();
        int depth = 0, start = 0;
        for (int i = 0; i < text.length(); ++i) {
            char c = text.charAt(i);
            if (c == '[' || c == '<')
                ++depth;
            else if (c == ']' || c == '>')
                --depth;
            else if (c == ',' && depth == 0) {
                out.add(text.substring(start, i));
                start = i + 1;
            }
        }
        if (start < text.length())
            out.add(text.substring(start));
        return out;
    }
    private static Type type(String text) {
        Type out = new Type();
        out.text = text;
        if (text.endsWith("?")) {
            out.shape = Shape.NULLABLE;
            out.parts.add(type(text.substring(0, text.length() - 1)));
        } else if (text.length() > 2 && text.endsWith("[]")) {
            out.shape = Shape.ARRAY;
            out.parts.add(type(text.substring(0, text.length() - 2)));
        } else if (text.length() >= 2 && text.startsWith("[") && text.endsWith("]")) {
            out.shape = Shape.FIXED;
            for (String p : split(text.substring(1, text.length() - 1)))
                out.parts.add(type(p));
        } else if (text.endsWith(">")) {
            Shape shape = text.startsWith("tuple<") ? Shape.TUPLE : text.startsWith("map<") ? Shape.MAP
                : text.startsWith("Result<") ? Shape.RESULT : Shape.SCALAR;
            if (shape != Shape.SCALAR) {
                out.shape = shape;
                for (String p : split(text.substring(text.indexOf('<') + 1, text.length() - 1)))
                    out.parts.add(type(p));
            }
        }
        return out;
    }
    private static boolean sequence(Object o) {
        return o instanceof Obj && (((Obj) o).kind == Obj.ARRAY || ((Obj) o).kind == Obj.TUPLE);
    }
    private static Slot unboxed(Slot s) {
        return s.base() == Slot.REF && s.o instanceof Node && ((Node) s.o).kind == Obj.BOX ? Core.boxed(s.o) : s;
    }
    private static Slot boxed(Frame f, Slot s) {
        Node box = Core.node(f, Obj.BOX);
        box.slots.add(s);
        return Slot.of(box);
    }
    static Slot number(Slot value, String type) {
        boolean real = type.equals("float") || type.equals("double");
        boolean unsigned = !real && type.charAt(0) == 'u';
        int bits = real ? 64 : Integer.parseInt(type.substring(1));
        int kind = value.base();
        long n = value.n;
        if (kind == Slot.REF) {
            if (!(value.o instanceof Str))
                throw new Fail("numeric cast requires a number or numeric string", "CastError");
            String text = ((Str) value.o).text;
            if (real) {
                Double d = Text.parseReal(text);
                if (d == null)
                    throw new Fail("invalid or out-of-range real string", "NumericError");
                n = Double.doubleToRawLongBits(d);
                kind = Slot.REAL;
            } else {
                Long l = unsigned ? Text.parseUnsigned(text) : Text.parseInt(text);
                if (l == null)
                    throw new Fail(unsigned ? "invalid or out-of-range unsigned integer string"
                                            : "invalid or out-of-range integer string", "NumericError");
                n = l;
                kind = unsigned ? Slot.UNSIGNED : Slot.INT;
            }
        }
        if (real) {
            double d = kind == Slot.REAL ? Double.longBitsToDouble(n) : kind == Slot.UNSIGNED ? Strings.unsigned(n)
                : kind == Slot.BOOL ? (n != 0 ? 1 : 0) : n;
            if (type.equals("float")) {
                if (!(Math.abs(d) <= Float.MAX_VALUE))
                    throw new Fail("floating cast out of range", "NumericError");
                d = (float) d;
            }
            return Slot.of(d);
        }
        if (kind == Slot.BOOL)
            n = n != 0 ? 1 : 0;
        if (kind == Slot.REAL) {
            double d = Double.longBitsToDouble(n);
            double low = unsigned ? 0 : -Math.scalb(1.0, bits - 1), high = Math.scalb(1.0, bits - (unsigned ? 0 : 1));
            if (!(d >= low && d < high))
                throw new Fail("floating to integer cast out of range", "NumericError");
            return new Slot(unsigned ? Slot.UNSIGNED : Slot.INT, unsigned ? Strings.toUnsigned(d) : (long) d, null);
        }
        boolean fits;
        if (unsigned)
            fits = (kind == Slot.UNSIGNED || n >= 0) && (bits == 64 || n >>> bits == 0);
        else
            fits = (kind != Slot.UNSIGNED || n >= 0) && (bits == 64 || (n << (64 - bits)) >> (64 - bits) == n);
        if (!fits)
            throw new Fail("integer cast out of range", "NumericError");
        return new Slot(unsigned ? Slot.UNSIGNED : Slot.INT, n, null);
    }
    private static Slot cast(Frame f, Slot value, Type source, Type target, boolean root, int depth) {
        if (depth > 128)
            throw new Fail("cast nesting exceeds 128", "CastError");
        if (source.text.equals(target.text) && !root)
            return value;
        if (target.text.equals("string"))
            return Slot.of(Core.string(f, value(value)));
        boolean ref = value.base() == Slot.REF;
        boolean isNull = ref && value.o == null;
        if (isNull && target.text.equals("bool"))
            return Slot.of(false);
        if (target.shape == Shape.NULLABLE) {
            if (isNull)
                return value;
            Type actual = source.shape == Shape.NULLABLE ? source.parts.get(0) : source;
            Slot present = cast(f, unboxed(value), actual, target.parts.get(0), false, depth + 1);
            return target.parts.get(0).primitive() ? boxed(f, present) : present;
        }
        boolean wrap = source.shape == Shape.NULLABLE && target.sequence() &&
            (target.shape == Shape.FIXED ? target.parts.size() == 1 && target.parts.get(0).text.equals(source.text)
                                         : target.parts.get(0).text.equals(source.text));
        if (source.shape == Shape.NULLABLE && !wrap) {
            if (isNull)
                throw new Fail("cannot cast null to a non-null type", "CastError");
            return cast(f, unboxed(value), source.parts.get(0), target, root, depth + 1);
        }
        Slot[] slots = {}, keys = {};
        if (ref && value.o instanceof Node) {
            slots = Core.items(value.o);
            if (value.o instanceof Table) {
                Vec k = ((Table) value.o).keys;
                keys = new Slot[k.size];
                for (int i = 0; i < keys.length; ++i)
                    keys[i] = k.get(i);
            }
        }
        if (target.shape == Shape.MAP) {
            Table out = new Table(Obj.MAP);
            f.add(out);
            String key = target.parts.get(0).text;
            out.objectKeys = key.equals("string");
            out.keyKind = out.objectKeys ? Slot.REF : key.equals("bool") ? Slot.BOOL
                : key.charAt(0) == 'u' ? Slot.UNSIGNED : Slot.INT;
            if (source.shape == Shape.MAP) {
                for (int i = 0; i < slots.length; ++i)
                    insert(f, out, keys[i], source.parts.get(0), slots[i], source.parts.get(1), target, depth);
            } else if (source.sequence() && ref && sequence(value.o)) {
                for (int i = 0; i < slots.length; ++i) {
                    Type pair = source.item(i);
                    Slot[] parts = slots[i].base() == Slot.REF && sequence(slots[i].o) ? Core.items(slots[i].o) : new Slot[0];
                    if (parts.length != 2 || !pair.sequence())
                        throw new Fail("map cast requires two-item pairs", "CastError");
                    insert(f, out, parts[0], pair.item(0), parts[1], pair.item(1), target, depth);
                }
            } else
                throw new Fail("map cast requires a map or sequence of pairs", "CastError");
            return Slot.of(out);
        }
        if (target.sequence()) {
            var items = new ArrayList<Slot>();
            var types = new ArrayList<Type>();
            if (source.shape == Shape.MAP) {
                for (int i = 0; i < slots.length; ++i) {
                    Node pair = Core.node(f, Obj.TUPLE);
                    pair.slots.add(keys[i]);
                    pair.slots.add(slots[i]);
                    items.add(Slot.of(pair));
                    types.add(type("[" + source.parts.get(0).text + "," + source.parts.get(1).text + "]"));
                }
            } else if (source.sequence() && ref && sequence(value.o)) {
                for (int i = 0; i < slots.length; ++i) {
                    items.add(slots[i]);
                    types.add(source.item(i));
                }
            } else {
                items.add(value);
                types.add(source);
            }
            if (target.shape == Shape.FIXED && items.size() != target.parts.size())
                throw new Fail("tuple cast length mismatch", "CastError");
            Node out = Core.node(f, target.shape == Shape.ARRAY ? Obj.ARRAY : Obj.TUPLE);
            for (int i = 0; i < items.size(); ++i)
                out.slots.add(cast(f, items.get(i), types.get(i), target.item(i), false, depth + 1));
            return Slot.of(out);
        }
        if (target.text.equals("bool")) {
            if (!ref)
                return Slot.of(value.base() == Slot.REAL ? value.real() != 0 : value.n != 0);
            if (value.o instanceof Str) {
                String text = ((Str) value.o).text;
                if (text.equals("true") || text.equals("1"))
                    return Slot.of(true);
                if (text.equals("false") || text.equals("0"))
                    return Slot.of(false);
                throw new Fail("boolean string must be true, false, 1, or 0", "CastError");
            }
            return Slot.of(!(sequence(value.o) || (value.o instanceof Node && ((Node) value.o).kind == Obj.MAP)) || slots.length > 0);
        }
        if (target.integer() || target.real()) {
            if (source.sequence() && ref && sequence(value.o)) {
                if (slots.length != 1)
                    throw new Fail("scalar cast requires a single-item sequence", "CastError");
                return cast(f, slots[0], source.item(0), target, false, depth + 1);
            }
            return number(value, target.text);
        }
        if (target.shape == Shape.RESULT && source.shape == Shape.RESULT) {
            Node out = Core.node(f, Obj.RESULT);
            int side = slots[0].n != 0 ? 0 : 1;
            out.slots.add(slots[0]);
            out.slots.add(cast(f, slots[1], source.parts.get(side), target.parts.get(side), false, depth + 1));
            return Slot.of(out);
        }
        if (ref && value.o instanceof Node) {
            Node p = (Node) value.o;
            if (p.kind == Obj.ELEMENT && (target.text.equals("element") || (target.text.equals("fragment") && p.text.isEmpty())))
                return value;
            if (target.text.equals(p.typeName()))
                return value;
        }
        if (source.text.equals(target.text))
            return value;
        throw new Fail("cannot cast " + Text.shownType(source.text) + " to " + Text.shownType(target.text), "CastError");
    }
    private static void insert(Frame f, Table out, Slot key, Type keyType, Slot item, Type itemType, Type target, int depth) {
        Slot k = cast(f, key, keyType, target.parts.get(0), false, depth + 1);
        Slot v = cast(f, item, itemType, target.parts.get(1), false, depth + 1);
        int i = out.find(k.n, k.o);
        if (i < 0)
            i = out.append(k.n, k.o);
        out.slots.set(i, v);
    }
    public static Obj fw_collection_cast(Frame f, Object box, String source, String target) throws Fail {
        Slot result = cast(f, Core.boxed(box), type(source), type(target), true, 0);
        Node out = Core.node(f, Obj.INSTANCE);
        out.slots.add(result);
        return out;
    }
}
