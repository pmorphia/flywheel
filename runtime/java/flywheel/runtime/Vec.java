package flywheel.runtime;

import java.util.Arrays;

/**
 * A growable list of slots. Numbers and references live in separate arrays that exist only when
 * used, and the kind is one number while every slot has the same one, so int[] and float[] values
 * are plain long arrays.
 */
final class Vec {
    private static final long[] NO_NUMBERS = {};
    private static final Object[] NO_OBJECTS = {};
    int size;
    long[] n = NO_NUMBERS;
    Object[] o = NO_OBJECTS;
    int kind;        // of every slot, while kinds is null
    int[] kinds;
    private boolean fresh = true; // no slot has been given a kind

    Vec() {}
    Vec(int size) {
        this.size = size;
    }
    /** Fields of a class: each field's kind is the same in all instances, which share `kinds`. */
    Vec(int size, int[] kinds) {
        this.size = size;
        this.kinds = kinds;
        fresh = false;
    }
    int kindAt(int i) {
        return kinds != null ? kinds[i] : kind;
    }
    private void setKind(int i, int k) {
        if (kinds != null) {
            if (kinds[i] != k)
                kinds[i] = k;
        } else if (kind != k) {
            if (fresh || size == 1)
                kind = k;
            else {
                kinds = new int[Math.max(size, 4)];
                Arrays.fill(kinds, 0, size, kind);
                kinds[i] = k;
            }
        }
        fresh = false;
    }
    private void numbers(int capacity) {
        n = Arrays.copyOf(n, Math.max(capacity, 4));
    }
    private void objects(int capacity) {
        o = Arrays.copyOf(o, Math.max(capacity, 4));
    }
    long number(int i) {
        return i < n.length ? n[i] : 0;
    }
    Object ref(int i) {
        return i < o.length ? o[i] : null;
    }
    void setNumber(int i, long value, int k) {
        if (i >= n.length)
            numbers(size);
        n[i] = value;
        if (kinds != null || kind != k || fresh)
            setKind(i, k);
    }
    /** Stores a reference the caller already counted; returns the one it replaces. */
    Object setRef(int i, Object value) {
        if (i >= o.length)
            objects(size);
        Object old = o[i];
        o[i] = value;
        if (kinds != null || kind != Slot.REF || fresh)
            setKind(i, Slot.REF);
        return old;
    }
    private int grow() {
        if (size == Integer.MAX_VALUE - 8)
            throw new Fail("collection is too large");
        int i = size++;
        if (kinds != null && i >= kinds.length)
            kinds = Arrays.copyOf(kinds, i * 2 + 4);
        if (kinds != null)
            kinds[i] = Slot.INT;
        if (i == 0 && kinds == null)
            fresh = true;
        return i;
    }
    void addNumber(long value, int k) {
        int i = grow();
        if (i >= n.length)
            numbers(i + (i >> 1) + 4);
        n[i] = value;
        if (kinds != null || kind != k || fresh)
            setKind(i, k);
    }
    void addRef(Object value) {
        int i = grow();
        if (i >= o.length)
            objects(i + (i >> 1) + 4);
        o[i] = value;
        if (kinds != null || kind != Slot.REF || fresh)
            setKind(i, Slot.REF);
    }
    void addEmpty() {
        int i = grow();
        if (i < n.length)
            n[i] = 0;
        if (i < o.length)
            o[i] = null;
    }
    Slot get(int i) {
        return new Slot(kindAt(i), number(i), ref(i));
    }
    /** Appends a copy of a slot, counting its reference. */
    void add(Slot s) {
        if (s.base() == Slot.REF) {
            Core.retain(s.o);
            addRef(s.o);
        } else
            addNumber(s.n, s.kind);
    }
    void set(int i, Slot s) {
        if (s.base() == Slot.REF) {
            Core.retain(s.o);
            Core.release(setRef(i, s.o));
        } else
            setNumber(i, s.n, s.kind);
    }
    void insert(int at) {
        addEmpty();
        int moved = size - 1 - at;
        if (size <= n.length) {
            System.arraycopy(n, at, n, at + 1, moved);
            n[at] = 0;
        } else if (n.length > at) {
            numbers(size);
            System.arraycopy(n, at, n, at + 1, moved);
            n[at] = 0;
        }
        if (size <= o.length) {
            System.arraycopy(o, at, o, at + 1, moved);
            o[at] = null;
        } else if (o.length > at) {
            objects(size);
            System.arraycopy(o, at, o, at + 1, moved);
            o[at] = null;
        }
        if (kinds != null) {
            System.arraycopy(kinds, at, kinds, at + 1, moved);
            kinds[at] = Slot.INT;
        }
    }
    /** Removes a slot; its reference passes to the caller. */
    Slot remove(int at) {
        Slot out = get(at);
        int moved = size - 1 - at;
        if (at + 1 < n.length)
            System.arraycopy(n, at + 1, n, at, Math.min(moved, n.length - at - 1));
        if (at + 1 < o.length)
            System.arraycopy(o, at + 1, o, at, Math.min(moved, o.length - at - 1));
        if (kinds != null)
            System.arraycopy(kinds, at + 1, kinds, at, moved);
        --size;
        if (size < o.length)
            o[size] = null;
        if (size < n.length)
            n[size] = 0;
        return out;
    }
    /** A copy of slots [from, to), with their references counted. */
    Vec copy(int from, int to) {
        Vec out = new Vec();
        out.size = to - from;
        out.kind = kind;
        out.fresh = fresh || to == from;
        if (kinds != null)
            out.kinds = Arrays.copyOfRange(kinds, from, Math.max(to, from));
        if (from < n.length)
            out.n = Arrays.copyOfRange(n, from, Math.min(to, n.length));
        if (from < o.length) {
            out.o = Arrays.copyOfRange(o, from, Math.min(to, o.length));
            for (Object x : out.o)
                Core.retain(x);
        }
        return out;
    }
    Vec copy() {
        return copy(0, size);
    }
    void addAll(Vec other) {
        int count = other.size;
        for (int i = 0; i < count; ++i)
            if ((other.kindAt(i) & 0xff) == Slot.REF) {
                Object x = other.ref(i);
                Core.retain(x);
                addRef(x);
            } else
                addNumber(other.number(i), other.kindAt(i));
    }
    void releaseAll() {
        for (int i = 0; i < o.length; ++i) {
            Object x = o[i];
            if (x != null) {
                o[i] = null;
                Core.release(x);
            }
        }
    }
}
