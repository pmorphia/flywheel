package flywheel.runtime;

import java.lang.invoke.MethodHandle;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;

/** Strings, arrays, and arithmetic. Every index and length of a string counts Unicode scalars. */
public final class Strings {
    private Strings() {}

    // Text ----------------------------------------------------------------------------------------
    public static Obj fw_concat(Frame f, Object a, Object b) throws Fail {
        return Core.string(f, Core.text(a).concat(Core.text(b)));
    }
    public static Obj fw_int_string(Frame f, long n) {
        return Core.string(f, Long.toString(n));
    }
    public static Obj fw_uint_string(Frame f, long n) {
        return Core.string(f, Long.toUnsignedString(n));
    }
    public static Obj fw_real_string(Frame f, double n) {
        return Core.string(f, Text.real(n));
    }
    public static Obj fw_bool_string(Frame f, long n) {
        return Core.string(f, n != 0 ? "true" : "false");
    }
    public static void fw_print(Object p) {
        Out.write(((Obj) p).text, true);
    }
    // String interpolation: no Flywheel code runs between fw_build_begin and fw_build_end.
    private static final ThreadLocal<StringBuilder> builds = ThreadLocal.withInitial(StringBuilder::new);
    private static StringBuilder single = new StringBuilder();

    private static StringBuilder build() {
        return Core.threads == 0 ? single : builds.get();
    }
    public static void fw_build_begin() {
        StringBuilder b = build();
        if (b.capacity() > 1 << 16)
            b = renew(b);
        b.setLength(0);
    }
    private static StringBuilder renew(StringBuilder old) {
        StringBuilder b = new StringBuilder();
        if (old == single)
            single = b;
        else
            builds.set(b);
        return b;
    }
    public static void fw_build_text(String text, long length) {
        build().append(text);
    }
    public static void fw_build_int(long n) {
        build().append(n);
    }
    public static void fw_build_real(double n) {
        build().append(Text.real(n));
    }
    public static void fw_build_string(Object text) {
        if (text != null)
            build().append(((Obj) text).text);
    }
    public static Obj fw_build_end(Frame f) {
        return Core.string(f, build());
    }
    static boolean equal(Object a, Object b) {
        return a == b || (a instanceof Str && b instanceof Str ? ((Str) a).text.equals(((Str) b).text)
            : a != null && b != null && !(a instanceof Obj) && !(b instanceof Obj) && a.equals(b));
    }
    public static long fw_equal(Object a, Object b) {
        return equal(a, b) ? 1 : 0;
    }

    /**
     * Simple case mapping for ASCII, Latin-1, Latin Extended-A, Greek, and Cyrillic, as in the
     * native runtime. In Latin Extended-A, 0x139-0x148 and 0x179-0x17e pair odd capitals with even
     * small letters; the rest of the block pairs even capitals with odd small letters.
     */
    static int caseMap(int c, boolean upper) {
        boolean pair = c >= 0x100 && c <= 0x17e && c != 0x130 && c != 0x131 && c != 0x138 && c != 0x149 && c != 0x178;
        boolean odd = (c >= 0x139 && c <= 0x148) || (c >= 0x179 && c <= 0x17e);
        boolean capital = c % 2 == (odd ? 1 : 0);
        if (upper) {
            if (c == 0xff)
                return 0x178;
            if (c == 0x3c2)
                return 0x3a3;
            if ((c >= 'a' && c <= 'z') || (c >= 0xe0 && c <= 0xfe && c != 0xf7) || (c >= 0x3b1 && c <= 0x3c9) ||
                (c >= 0x430 && c <= 0x44f))
                return c - 0x20;
            if (c >= 0x450 && c <= 0x45f)
                return c - 0x50;
            return pair && !capital ? c - 1 : c;
        }
        if (c == 0x178)
            return 0xff;
        if ((c >= 'A' && c <= 'Z') || (c >= 0xc0 && c <= 0xde && c != 0xd7) ||
            (c >= 0x391 && c <= 0x3a9 && c != 0x3a2) || (c >= 0x410 && c <= 0x42f))
            return c + 0x20;
        if (c >= 0x400 && c <= 0x40f)
            return c + 0x50;
        return pair && capital ? c + 1 : c;
    }
    static boolean space(int c) {
        return c == ' ' || (c >= 9 && c <= 13) || c == 0x85 || c == 0xa0 || c == 0x1680 ||
            (c >= 0x2000 && c <= 0x200a) || c == 0x2028 || c == 0x2029 || c == 0x202f || c == 0x205f || c == 0x3000;
    }
    /**
     * Slice bounds: negative values count from the end and results are clamped. Mode 0 has no end,
     * 1 an exclusive end (a..&lt;b), and 2 an inclusive end (a..b).
     */
    static long[] bounds(long size, long begin, long end, long mode) {
        if (mode == 0)
            end = size;
        if (begin < 0)
            begin += size;
        if (end < 0)
            end += size;
        if (mode == 2 && end != Long.MAX_VALUE)
            ++end;
        begin = Math.max(0, Math.min(begin, size));
        end = Math.max(begin, Math.min(end, size));
        return new long[] {begin, end};
    }
    static Node array(Frame f, List<String> items) {
        Node out = Core.node(f, Obj.ARRAY);
        for (String s : items)
            out.slots.addRef(new Str(s));
        return out;
    }
    public static Obj fw_char_string(Frame f, long scalar) throws Fail {
        if (!Text.validScalar(scalar))
            throw new Fail("invalid Unicode scalar", "CastError");
        return Core.string(f, Text.of((int) scalar));
    }
    public static long fw_string_to_char(Object s) throws Fail {
        String text = Core.text(s);
        if (text.isEmpty() || text.length() > Text.width(text.charAt(0)))
            throw new Fail("char() requires a string holding exactly one character", "CastError");
        return Text.scalar(text, 0);
    }
    public static long fw_int_to_char(long v) throws Fail {
        if (!Text.validScalar(v))
            throw new Fail("integer is not a Unicode scalar value", "CastError");
        return v;
    }
    /** Where character `index` starts, or the end. */
    private static int offset(Str s, long index) {
        if (s.length() == s.text.length())
            return (int) Math.min(index, s.text.length());
        int at = 0;
        for (; index > 0 && at < s.text.length(); --index)
            at += Text.width(s.text.charAt(at));
        return Math.min(at, s.text.length());
    }
    public static long fw_string_char_at(Object o, long index) throws Fail {
        Core.text(o);
        Str s = (Str) o;
        int at = index < 0 ? s.text.length() : offset(s, index);
        if (at >= s.text.length())
            throw new Fail("string index out of bounds", "IndexError");
        return Text.scalar(s.text, at);
    }
    public static Obj fw_string_chars(Frame f, Object s) throws Fail {
        Node out = Core.node(f, Obj.ARRAY);
        String text = Core.text(s);
        for (int i = 0; i < text.length(); i += Text.width(text.charAt(i)))
            out.slots.addNumber(Text.scalar(text, i), Slot.CHAR);
        return out;
    }
    /** 0 upper, 1 lower, 2 trim, 3 trim_start, 4 trim_end, 5 reverse. */
    public static Obj fw_string_transform(Frame f, Object s, long operation) throws Fail {
        int[] chars = Text.decode(Core.text(s));
        int begin = 0, end = chars.length;
        if (operation <= 1)
            for (int i = 0; i < end; ++i)
                chars[i] = caseMap(chars[i], operation == 0);
        else if (operation == 5)
            for (int i = 0, j = end - 1; i < j; ++i, --j) {
                int c = chars[i];
                chars[i] = chars[j];
                chars[j] = c;
            }
        else {
            if (operation != 4)
                while (begin < end && space(chars[begin]))
                    ++begin;
            if (operation != 3)
                while (end > begin && space(chars[end - 1]))
                    --end;
        }
        return Core.string(f, Text.encode(chars, begin, end));
    }
    static List<String> lines(String text) {
        var out = new ArrayList<String>();
        int start = 0;
        for (int i = 0; i < text.length(); ++i) {
            char c = text.charAt(i);
            if (c == '\n' || c == '\r') {
                out.add(text.substring(start, i));
                if (c == '\r' && i + 1 < text.length() && text.charAt(i + 1) == '\n')
                    ++i;
                start = i + 1;
            }
        }
        if (start < text.length())
            out.add(text.substring(start));
        return out;
    }
    /** A null separator splits on runs of whitespace and drops empty pieces. */
    public static Obj fw_string_split(Frame f, Object s, Object separator, long lines) throws Fail {
        String text = Core.text(s);
        if (lines != 0)
            return array(f, lines(text));
        var pieces = new ArrayList<String>();
        if (separator == null) {
            int[] chars = Text.decode(text);
            for (int i = 0; i < chars.length;) {
                while (i < chars.length && space(chars[i]))
                    ++i;
                int begin = i;
                while (i < chars.length && !space(chars[i]))
                    ++i;
                if (i > begin)
                    pieces.add(Text.encode(chars, begin, i));
            }
        } else {
            String sep = Core.text(separator);
            if (sep.isEmpty())
                throw new Fail("split separator cannot be empty; use chars() instead");
            int begin = 0;
            for (int at; (at = text.indexOf(sep, begin)) >= 0; begin = at + sep.length())
                pieces.add(text.substring(begin, at));
            pieces.add(text.substring(begin));
        }
        return array(f, pieces);
    }
    public static Obj fw_string_replace(Frame f, Object s, Object from, Object to) throws Fail {
        if (Core.text(from).isEmpty())
            throw new Fail("replace() requires a non-empty search string");
        return Core.string(f, Core.text(s).replace(Core.text(from), Core.text(to)));
    }
    /** 0 find, 1 contains, 2 starts_with, 3 ends_with, 4 count, 5 find_last. */
    public static long fw_string_search(Object s, Object needle, long operation) throws Fail {
        String text = Core.text(s), sub = Core.text(needle);
        switch ((int) operation) {
        case 1:
            return text.contains(sub) ? 1 : 0;
        case 2:
            return text.startsWith(sub) ? 1 : 0;
        case 3:
            return text.endsWith(sub) ? 1 : 0;
        case 4: {
            if (sub.isEmpty())
                throw new Fail("count() requires a non-empty search string");
            long n = 0;
            for (int at = text.indexOf(sub); at >= 0; at = text.indexOf(sub, at + sub.length()))
                ++n;
            return n;
        }
        default:
            int at = operation == 5 ? text.lastIndexOf(sub) : text.indexOf(sub);
            return at < 0 ? -1 : Text.length(text.substring(0, at));
        }
    }
    public static Obj fw_string_slice(Frame f, Object o, long begin, long end, long mode) throws Fail {
        Core.text(o);
        Str s = (Str) o;
        long[] b = bounds(s.length(), begin, end, mode);
        return Core.string(f, s.text.substring(offset(s, b[0]), offset(s, b[1])));
    }
    public static Obj fw_string_pad(Frame f, Object s, long width, Object fill, long atEnd) throws Fail {
        String text = Core.text(s), with = Core.text(fill);
        if (Text.length(with) != 1)
            throw new Fail("padding must be exactly one character");
        long missing = width - ((Str) s).length();
        String pad = missing > 0 ? with.repeat((int) Math.min(missing, Integer.MAX_VALUE)) : "";
        return Core.string(f, atEnd != 0 ? text + pad : pad + text);
    }
    public static long fw_string_order(Object a, Object b) throws Fail {
        return Integer.signum(Core.text(a).compareTo(Core.text(b)));
    }
    public static long fw_parse_int(Object s) throws Fail {
        return Format.number(Slot.of(s), "i64").n;
    }
    public static long fw_parse_uint(Object s) throws Fail {
        return Format.number(Slot.of(s), "u64").n;
    }
    public static double fw_parse_real(Object s) throws Fail {
        return Format.number(Slot.of(s), "double").real();
    }

    // Arrays --------------------------------------------------------------------------------------
    private static int compare(Slot a, Slot b) {
        switch (a.base()) {
        case Slot.UNSIGNED:
            return Long.compareUnsigned(a.n, b.n);
        case Slot.REAL: {
            double x = a.real(), y = b.real();
            return x < y ? -1 : x > y ? 1 : 0;
        }
        case Slot.REF:
            return ((Str) a.o).text.compareTo(((Str) b.o).text);
        default:
            return Long.compare(a.n, b.n);
        }
    }
    static boolean equal(Slot a, Slot b) {
        if (a.base() == Slot.REAL || b.base() == Slot.REAL)
            return a.real() == b.real();
        if (a.base() == Slot.REF || b.base() == Slot.REF)
            return equal(a.o, b.o);
        return a.n == b.n;
    }
    private static long mix(long h, long v) {
        return h ^ (v + 0x9e3779b97f4a7c15L + (h << 6) + (h >>> 2));
    }
    /** Structural hashing and equality for tuple map keys (strings, primitives, nested tuples). */
    static long hash(Object o) {
        if (o == null)
            return 0;
        if (o instanceof Str)
            return ((Str) o).text.hashCode() * 0x9e3779b97f4a7c15L;
        if (o instanceof Node && structural((Node) o)) {
            Vec v = ((Node) o).slots;
            long h = 1469598103934665603L + ((Node) o).kind;
            for (int i = 0; i < v.size; ++i) {
                int kind = v.kindAt(i) & 0xff;
                h = mix(h, kind == Slot.REF ? hash(v.ref(i))
                    : kind == Slot.REAL && Double.longBitsToDouble(v.number(i)) == 0 ? 0 : v.number(i));
            }
            return h;
        }
        return System.identityHashCode(o);
    }
    private static boolean structural(Node p) {
        return p.kind == Obj.TUPLE || p.kind == Obj.ARRAY || p.kind == Obj.BOX;
    }
    static boolean same(Object a, Object b) {
        if (a == b)
            return true;
        if (a instanceof Str && b instanceof Str)
            return ((Str) a).text.equals(((Str) b).text);
        if (!(a instanceof Node) || !(b instanceof Node) || ((Node) a).kind != ((Node) b).kind || !structural((Node) a))
            return false;
        Vec x = ((Node) a).slots, y = ((Node) b).slots;
        if (x.size != y.size)
            return false;
        for (int i = 0; i < x.size; ++i) {
            int k = x.kindAt(i) & 0xff, l = y.kindAt(i) & 0xff;
            if (k == Slot.REF || l == Slot.REF) {
                if (k != l || !same(x.ref(i), y.ref(i)))
                    return false;
            } else if (k == Slot.REAL ? Double.longBitsToDouble(x.number(i)) != Double.longBitsToDouble(y.number(i))
                                      : x.number(i) != y.number(i))
                return false;
        }
        return true;
    }
    public static long fw_structural_hash(Object key) {
        return hash(key);
    }
    /** Equality of nullable primitives: both null, or both present with equal values. */
    public static long fw_box_equal(Object a, Object b) throws Fail {
        if (a == null || b == null)
            return a == b ? 1 : 0;
        return equal(Core.boxed(a), Core.boxed(b)) ? 1 : 0;
    }
    public static long fw_contains_int(Object p, long item) throws Fail {
        Node a = Core.node(p);
        synchronized (a) {
            for (int i = 0; i < a.slots.size; ++i)
                if (a.slots.number(i) == item)
                    return 1;
        }
        return 0;
    }
    public static long fw_contains_real(Object p, double item) throws Fail {
        Node a = Core.node(p);
        synchronized (a) {
            for (int i = 0; i < a.slots.size; ++i)
                if (Double.longBitsToDouble(a.slots.number(i)) == item)
                    return 1;
        }
        return 0;
    }
    public static long fw_contains_object(Object p, Object item) throws Fail {
        Node a = Core.node(p);
        synchronized (a) {
            for (int i = 0; i < a.slots.size; ++i)
                if (equal(a.slots.ref(i), item))
                    return 1;
        }
        return 0;
    }
    public static Obj fw_array_join(Frame f, Object array, Object separator) throws Fail {
        String sep = Core.text(separator);
        StringBuilder out = new StringBuilder();
        boolean first = true;
        for (Slot item : Core.items(array)) {
            if (!first)
                out.append(sep);
            first = false;
            Str s = item.string();
            out.append(s != null ? s.text : Format.value(item));
        }
        return Core.string(f, out);
    }
    public static long fw_array_append(Object p) throws Fail {
        if (Core.frozen(p))
            return 0;
        Node a = Core.node(p);
        synchronized (a) {
            a.slots.addEmpty();
            return a.slots.size - 1;
        }
    }
    public static void fw_array_sort(Object p) throws Fail {
        if (Core.frozen(p))
            return;
        Node a = Core.node(p);
        synchronized (a) {
            Vec v = a.slots;
            if (v.kinds == null && v.n.length >= v.size && v.size > 0 && v.kind != Slot.REF && v.kind != Slot.REAL &&
                v.kind != Slot.UNSIGNED) {
                Arrays.sort(v.n, 0, v.size);
                return;
            }
            Slot[] items = Core.items(a);
            if (items.length > 1)
                for (Slot s : items) {
                    if (s.base() == Slot.REAL && s.real() != s.real())
                        throw new Fail("cannot sort NaN values", "NumericError");
                    if (s.base() == Slot.REF && !(s.o instanceof Str))
                        throw new Fail("sort() without a comparator requires numbers, chars, bools, or strings");
                }
            Arrays.sort(items, Strings::compare);
            place(v, items);
        }
    }
    /** Puts back slots in a new order; no reference count changes. */
    private static void place(Vec v, Slot[] items) {
        for (int i = 0; i < items.length; ++i)
            if (items[i].base() == Slot.REF)
                v.setRef(i, items[i].o);
            else
                v.setNumber(i, items[i].n, items[i].kind);
    }
    /** Sorts with a generated callback: less(closure, array, i, j) compares the original items. */
    public static void fw_array_sort_by(Object p, Object closure, MethodHandle less) throws Fail {
        if (Core.frozen(p))
            return;
        // The comparator is Flywheel code, so it runs without the array's lock. A merge sort, as
        // the comparator need not be consistent (which Java's own sorts reject).
        Node a = Core.node(p);
        int size = a.slots.size;
        int[] order = new int[size], spare = new int[size];
        for (int i = 0; i < size; ++i)
            order[i] = i;
        for (int from = 0; from < size; from += 8) // insertion sort of short runs
            for (int i = from + 1; i < Math.min(from + 8, size); ++i) {
                int x = order[i], j = i;
                for (; j > from && less(less, closure, p, x, order[j - 1]); --j)
                    order[j] = order[j - 1];
                order[j] = x;
            }
        for (int run = 8; run < size; run *= 2) {
            for (int from = 0; from < size; from += run * 2) {
                int middle = Math.min(from + run, size), to = Math.min(middle + run, size);
                int i = from, j = middle;
                for (int k = from; k < to; ++k)
                    spare[k] = j < to && (i == middle || less(less, closure, p, order[j], order[i])) ? order[j++] : order[i++];
            }
            int[] swap = order;
            order = spare;
            spare = swap;
        }
        synchronized (a) {
            if (a.slots.size != size)
                throw new Fail("array changed size while sorting");
            Slot[] old = Core.items(a), sorted = new Slot[size];
            for (int i = 0; i < size; ++i)
                sorted[i] = old[order[i]];
            place(a.slots, sorted);
        }
    }
    private static boolean less(MethodHandle code, Object closure, Object array, int i, int j) {
        long result;
        try {
            result = (long) code.invokeExact(closure, array, (long) i, (long) j);
        } catch (Throwable t) {
            throw Core.rethrow(t);
        }
        Core.check();
        return result != 0;
    }
    public static void fw_array_reverse(Object p) throws Fail {
        if (Core.frozen(p))
            return;
        Node a = Core.node(p);
        synchronized (a) {
            Slot[] items = Core.items(a);
            Slot[] turned = new Slot[items.length];
            for (int i = 0; i < items.length; ++i)
                turned[i] = items[items.length - 1 - i];
            place(a.slots, turned);
        }
    }
    public static Obj fw_array_slice(Frame f, Object p, long begin, long end, long mode) throws Fail {
        Node a = Core.node(p);
        synchronized (a) {
            long[] b = bounds(a.slots.size, begin, end, mode);
            return Core.own(f, new Node(a.kind, a.slots.copy((int) b[0], (int) b[1])));
        }
    }
    /** Searches for the item in slot 0 of `box`; returns the first index or -1. */
    public static long fw_array_index_of(Object p, Object box) throws Fail {
        Slot item = Core.boxed(box);
        Node a = Core.node(p);
        synchronized (a) {
            for (int i = 0; i < a.slots.size; ++i)
                if (equal(a.slots.get(i), item))
                    return i;
        }
        return -1;
    }
    /** Opens slot `index` (0..length) for an inserted value and returns it. */
    public static long fw_array_insert(Object p, long index) throws Fail {
        if (Core.frozen(p))
            return 0;
        Node a = Core.node(p);
        synchronized (a) {
            if (index < 0 || index > a.slots.size)
                throw new Fail("insert index out of bounds", "IndexError");
            a.slots.insert((int) index);
        }
        return index;
    }
    public static void fw_array_remove_at(Object p, long index) throws Fail {
        if (Core.frozen(p))
            return;
        Node a = Core.node(p);
        Slot removed;
        synchronized (a) {
            if (index < 0 || index >= a.slots.size)
                throw new Fail("remove_at index out of bounds", "IndexError");
            removed = a.slots.remove((int) index);
        }
        Core.release(removed.o);
    }
    public static Obj fw_array_copy(Frame f, Object p) throws Fail {
        Node a = Core.node(p);
        synchronized (a) {
            return Core.own(f, new Node(a.kind, a.slots.copy()));
        }
    }
    public static void fw_array_extend(Object p, Object other) throws Fail {
        if (Core.frozen(p))
            return;
        Node a = Core.node(p), b = Core.node(other);
        Vec items;
        synchronized (b) {
            items = b.slots.copy();
        }
        synchronized (a) {
            a.slots.addAll(items);
        }
        items.releaseAll();
    }
    public static Obj fw_repeat(Frame f, Object source, long count) throws Fail {
        if (count < 0)
            throw new Fail("repetition count must be non-negative", "NumericError");
        if (source instanceof Str) {
            String text = ((Str) source).text;
            if (text.isEmpty())
                return Core.string(f, "");
            if (count > Integer.MAX_VALUE / text.length())
                throw new Fail("string repetition size overflow", "NumericError");
            return Core.string(f, text.repeat((int) count));
        }
        Node a = Core.node(source);
        if (a.kind != Obj.ARRAY && a.kind != Obj.TUPLE)
            throw new Fail("only arrays, tuples, and strings can be repeated", "CastError");
        Node out = Core.node(f, a.kind);
        Vec items;
        synchronized (a) {
            items = a.slots.copy();
        }
        if (items.size > 0 && count > (Integer.MAX_VALUE - 16) / items.size)
            throw new Fail("collection repetition size overflow", "NumericError");
        for (long i = 0; i < count && items.size > 0; ++i)
            out.slots.addAll(items);
        items.releaseAll();
        return out;
    }
    private static Node range(Frame f, int kind, long begin, long count) {
        if (count < 0 || count > Integer.MAX_VALUE - 16)
            throw new Fail("range size overflow", "NumericError");
        Node out = Core.node(f, kind);
        out.slots = new Vec((int) count);
        if (count > 0) {
            long[] n = new long[(int) count];
            for (int i = 0; i < n.length; ++i)
                n[i] = begin + i;
            out.slots.setNumber(0, begin, Slot.INT);
            out.slots.n = n;
        }
        return out;
    }
    public static Obj fw_range(Frame f, long begin, long end) throws Fail {
        return range(f, Obj.ARRAY, begin, end < begin ? 0 : end - begin);
    }
    public static Obj fw_tuple_range(Frame f, long begin, long end, long inclusive) throws Fail {
        if (end < begin || (inclusive == 0 && end == begin))
            return Core.node(f, Obj.TUPLE);
        long count = end - begin;
        if (inclusive != 0)
            count = count == -1 || count == Long.MAX_VALUE ? -1 : count + 1;
        return range(f, Obj.TUPLE, begin, count);
    }

    // Arithmetic ----------------------------------------------------------------------------------
    static double unsigned(long n) {
        if (n >= 0)
            return n;
        // Halve with the lost bit kept sticky, so that the conversion rounds once.
        return (double) ((n >>> 1) | (n & 1)) * 2.0;
    }
    static long toUnsigned(double d) {
        return d < 0x1p63 ? (long) d : (long) (d - 0x1p63) ^ Long.MIN_VALUE;
    }
    public static double uitofp(long n) {
        return unsigned(n);
    }
    public static float uitofpf(long n) {
        return n >= 0 ? (float) n : (float) ((n >>> 1) | (n & 1)) * 2.0f;
    }
    public static long fptoui(double d) {
        return toUnsigned(d);
    }
    public static double fw_sqrt(double n) {
        return Math.sqrt(n);
    }
    public static double fw_sin(double n) {
        return Math.sin(n);
    }
    public static double fw_cos(double n) {
        return Math.cos(n);
    }
    public static double fw_pow(double a, double b) {
        return a == 1 || (a == -1 && Double.isInfinite(b)) ? 1 : Math.pow(a, b);
    }
    static double round(double x) {
        double t = x < 0 ? Math.ceil(x) : Math.floor(x);
        return Math.abs(x - t) >= 0.5 ? t + Math.signum(x) : t;
    }
    /** C's round(): half away from zero. */
    public static double fround(double x) {
        double r = round(x);
        return r == 0 ? Math.copySign(0.0, x) : r;
    }
    public static double ftrunc(double x) {
        return x < 0 ? Math.ceil(x) : Math.floor(x);
    }
    public static double fw_math_unary(double x, long operation) {
        switch ((int) operation) {
        case 0:
            return Math.floor(x);
        case 1:
            return Math.ceil(x);
        case 2:
            return fround(x);
        case 3:
            return ftrunc(x);
        case 4:
            return Math.log(x);
        case 5:
            return Math.log10(x);
        case 6:
            return log2(x);
        case 7:
            return Math.exp(x);
        case 8:
            return Math.tan(x);
        case 9:
            return Math.asin(x);
        case 10:
            return Math.acos(x);
        case 11:
            return Math.atan(x);
        case 13:
            return Math.cbrt(x);
        default:
            return Math.abs(x);
        }
    }
    public static double log2(double x) {
        if (x > 0 && !Double.isInfinite(x)) {
            int e = Math.getExponent(x);
            if (e >= Double.MIN_EXPONENT && Math.scalb(1.0, e) == x)
                return e;
        }
        return Math.log(x) / Math.log(2);
    }
    private static long gcd(long a, long b) {
        long x = a < 0 ? -a : a, y = b < 0 ? -b : b;
        while (y != 0) {
            long t = Long.remainderUnsigned(x, y);
            x = y;
            y = t;
        }
        return x;
    }
    public static long fw_math_gcd(long a, long b) throws Fail {
        long g = gcd(a, b);
        if (g < 0)
            throw new Fail("integer overflow in math.gcd", "NumericError");
        return g;
    }
    public static long fw_math_lcm(long a, long b) throws Fail {
        if (a == 0 || b == 0)
            return 0;
        long x = Long.divideUnsigned(a < 0 ? -a : a, fw_math_gcd(a, b)), y = b < 0 ? -b : b;
        if (x < 0 || y < 0 || Math.multiplyHigh(x, y) != 0 || x * y < 0)
            throw new Fail("integer overflow in math.lcm", "NumericError");
        return x * y;
    }
    public static long fw_math_factorial(long n) throws Fail {
        if (n < 0)
            throw new Fail("math.factorial requires a non-negative integer", "ValueError");
        if (n > 20)
            throw new Fail("integer overflow in math.factorial", "NumericError");
        long r = 1;
        for (long i = 2; i <= n; ++i)
            r *= i;
        return r;
    }
    public static double fw_math_binary(double a, double b, long operation) {
        return operation == 0 ? Math.atan2(a, b) : Math.hypot(a, b);
    }

    /** std::mt19937_64, so that a seed gives the numbers it gives in native programs. */
    static final class Random {
        private final long[] state = new long[312];
        private int at;
        Random(long seed) {
            state[0] = seed;
            for (int i = 1; i < 312; ++i)
                state[i] = 6364136223846793005L * (state[i - 1] ^ (state[i - 1] >>> 62)) + i;
            at = 312;
        }
        long next() {
            if (at == 312) {
                for (int i = 0; i < 312; ++i) {
                    long y = (state[i] & 0xffffffff80000000L) | (state[(i + 1) % 312] & 0x7fffffffL);
                    state[i] = state[(i + 156) % 312] ^ (y >>> 1) ^ ((y & 1) != 0 ? 0xb5026f5aa96619e9L : 0);
                }
                at = 0;
            }
            long x = state[at++];
            x ^= (x >>> 29) & 0x5555555555555555L;
            x ^= (x << 17) & 0x71d67fffeda60000L;
            x ^= (x << 37) & 0xfff7eee000000000L;
            return x ^ (x >>> 43);
        }
        /** Uniform in [low, high], as libstdc++ draws it (Lemire's method). */
        long between(long low, long high) {
            long range = high - low + 1;
            if (range == 0)
                return next() + low;
            long x = next(), lowBits = x * range;
            if (Long.compareUnsigned(lowBits, range) < 0) {
                long threshold = Long.remainderUnsigned(-range, range);
                while (Long.compareUnsigned(lowBits, threshold) < 0) {
                    x = next();
                    lowBits = x * range;
                }
            }
            long top = Math.multiplyHigh(x, range) + ((x >> 63) & range) + ((range >> 63) & x);
            return top + low;
        }
    }
    private static final ThreadLocal<Random> randoms =
        ThreadLocal.withInitial(() -> new Random(new java.security.SecureRandom().nextLong()));

    public static double fw_random() {
        double d = unsigned(randoms.get().next()) * 0x1p-64;
        return d >= 1 ? Math.nextDown(1.0) : d;
    }
    public static long fw_random_int(long low, long high) throws Fail {
        if (low > high)
            throw new Fail("random_int requires low <= high", "NumericError");
        return randoms.get().between(low, high);
    }
    public static void fw_random_seed(long seed) {
        randoms.set(new Random(seed));
    }
}
