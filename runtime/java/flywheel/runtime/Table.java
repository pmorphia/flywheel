package flywheel.runtime;

import java.lang.invoke.MethodHandle;
import java.util.Arrays;

/**
 * A map, or a set (a map whose values are unused). Keys and values are parallel lists in insertion
 * order; an open-addressing index finds a key's position.
 */
public final class Table extends Node {
    Vec keys = new Vec();
    int keyKind;      // a slot kind: an enum's id is in its upper bits
    boolean objectKeys;
    int hashMode;     // 1: tuple keys, structural; 2: class keys, with their own hash and equals
    long[] hashes = {}; // of hashed keys
    private int[] index; // position + 1, or 0

    Table(int kind) {
        super(kind);
    }
    private static int spread(long h) {
        h *= 0x9e3779b97f4a7c15L;
        return (int) (h >>> 32);
    }
    private static int hash(String s) {
        return s.hashCode() * 0x9e3779b1;
    }
    private int hashAt(int position) {
        if (hashMode != 0)
            return spread(hashes[position]);
        if (!objectKeys)
            return spread(keys.number(position));
        Object key = keys.ref(position);
        return key instanceof Str ? hash(((Str) key).text) : System.identityHashCode(key);
    }
    private void place(int position) {
        int mask = index.length - 1;
        int at = hashAt(position) & mask;
        while (index[at] != 0)
            at = (at + 1) & mask;
        index[at] = position + 1;
    }
    void reindex() {
        int capacity = 16;
        while (capacity < keys.size * 2)
            capacity *= 2;
        index = new int[capacity];
        for (int i = 0; i < keys.size; ++i)
            place(i);
    }
    private void prepare() {
        if (index == null)
            reindex();
    }
    int find(long number, Object key) {
        prepare();
        int mask = index.length - 1;
        if (!objectKeys) {
            long[] n = keys.n;
            for (int at = spread(number) & mask; index[at] != 0; at = (at + 1) & mask)
                if (n[index[at] - 1] == number)
                    return index[at] - 1;
            return -1;
        }
        if (key instanceof Str) {
            String text = ((Str) key).text;
            for (int at = hash(text) & mask; index[at] != 0; at = (at + 1) & mask) {
                Object other = keys.ref(index[at] - 1);
                if (other == key || (other instanceof Str && ((Str) other).text.equals(text)))
                    return index[at] - 1;
            }
            return -1;
        }
        for (int at = System.identityHashCode(key) & mask; index[at] != 0; at = (at + 1) & mask)
            if (Strings.equal(keys.ref(index[at] - 1), key))
                return index[at] - 1;
        return -1;
    }
    /** Positions whose key has this hash. */
    int[] candidates(long hash) {
        prepare();
        int mask = index.length - 1, count = 0;
        int[] out = new int[2];
        for (int at = spread(hash) & mask; index[at] != 0; at = (at + 1) & mask)
            if (hashes[index[at] - 1] == hash) {
                if (count == out.length)
                    out = Arrays.copyOf(out, count * 2);
                out[count++] = index[at] - 1;
            }
        return Arrays.copyOf(out, count);
    }
    void addHash(long hash) {
        int n = keys.size;
        if (n >= hashes.length)
            hashes = Arrays.copyOf(hashes, n * 2 + 4);
        hashes[n] = hash;
    }
    /** Adds a key (counting its reference) with an empty value, and returns its position. */
    int append(long number, Object key) {
        prepare();
        if (objectKeys) {
            Core.retain(key);
            keys.addRef(key);
        } else
            keys.addNumber(number, keyKind);
        slots.addEmpty();
        int position = keys.size - 1;
        if (keys.size * 2 > index.length)
            reindex();
        else
            place(position);
        return position;
    }
    private void unplace(int position) {
        if (index == null)
            return;
        int mask = index.length - 1;
        int hole = hashAt(position) & mask;
        while (index[hole] != position + 1)
            hole = (hole + 1) & mask;
        for (int at = (hole + 1) & mask; index[at] != 0; at = (at + 1) & mask) {
            int home = hashAt(index[at] - 1) & mask;
            if (((at - home) & mask) >= ((at - hole) & mask)) {
                index[hole] = index[at];
                hole = at;
            }
        }
        index[hole] = 0;
        if (position != keys.size - 1)
            for (int i = 0; i < index.length; ++i)
                if (index[i] > position + 1)
                    --index[i];
    }
    /** Removes an entry; its references pass to the caller. */
    Slot[] remove(int position) {
        unplace(position);
        Slot key = keys.remove(position), value = slots.remove(position);
        if (hashMode != 0)
            System.arraycopy(hashes, position + 1, hashes, position, keys.size - position);
        return new Slot[] {key, value};
    }
    Object value(String key) {
        int i = find(0, new Probe(key).key);
        return i < 0 ? null : slots.ref(i);
    }
    /** A string to look up that is not counted among the live objects. */
    static final class Probe {
        final Str key;
        Probe(String text) {
            key = new Str(text);
            Core.release(key);
        }
    }
    /** Sets a string key; the reference in `value` is counted. */
    void put(String key, Slot value) {
        Str k = new Str(key);
        int i = find(0, k);
        if (i < 0)
            i = append(0, k);
        Core.release(k);
        slots.set(i, value);
    }
    static Table strings(Frame f) {
        Table t = new Table(MAP);
        t.objectKeys = true;
        t.keyKind = Slot.REF;
        f.add(t);
        return t;
    }
    static Table of(Object p) {
        if (p instanceof Table)
            return (Table) p;
        throw new Fail("expected a map");
    }

    // Generated code ------------------------------------------------------------------------------
    /**
     * Bits 0-7: the key kind (7 tuple and 8 class keys are hashed references); bits 8-39: the enum
     * id of enum keys; bit 40 makes a set.
     */
    public static Obj fw_map_new(Frame f, long bits) {
        Table t = new Table((bits >> 40 & 1) != 0 ? SET : MAP);
        int kind = (int) (bits & 0xff);
        t.keyKind = kind >= 7 ? Slot.REF : (int) bits;
        t.objectKeys = kind == Slot.REF || kind >= 7;
        if (kind >= 7)
            t.hashMode = kind == 7 ? 1 : 2;
        f.add(t);
        return t;
    }
    public static long fw_map_index(Object p, long number, Object key, long insert) throws Fail {
        if (insert != 0 && Core.frozen(p))
            return 0;
        Table t = of(p);
        if (Core.threads != 0)
            synchronized (t) {
                return t.lookup(number, key, insert != 0);
            }
        return t.lookup(number, key, insert != 0);
    }
    private int lookup(long number, Object key, boolean insert) {
        int i = find(number, key);
        if (i >= 0)
            return i;
        if (!insert)
            throw new Fail("map key not found", "KeyError");
        return append(number, key);
    }
    public static long fw_map_has(Object p, long number, Object key) throws Fail {
        Table t = of(p);
        if (Core.threads != 0)
            synchronized (t) {
                return t.find(number, key) >= 0 ? 1 : 0;
            }
        return t.find(number, key) >= 0 ? 1 : 0;
    }
    public static long fw_map_remove(Object p, long number, Object key) throws Fail {
        if (Core.frozen(p))
            return 0;
        Table t = of(p);
        Slot[] removed;
        synchronized (t) {
            int i = t.find(number, key);
            if (i < 0)
                return 0;
            removed = t.remove(i);
        }
        Core.release(removed[0].o);
        Core.release(removed[1].o);
        return 1;
    }
    public static void fw_map_remove_at(Object p, long at) throws Fail {
        if (Core.frozen(p))
            return;
        Table t = of(p);
        Slot[] removed;
        synchronized (t) {
            if (at < 0 || at >= t.keys.size)
                throw new Fail("map index out of bounds", "IndexError");
            removed = t.remove((int) at);
        }
        Core.release(removed[0].o);
        Core.release(removed[1].o);
    }
    public static Obj fw_map_keys(Frame f, Object p) throws Fail {
        Table t = of(p);
        synchronized (t) {
            return Core.own(f, new Node(ARRAY, t.keys.copy()));
        }
    }
    public static Obj fw_map_values(Frame f, Object p) throws Fail {
        Table t = of(p);
        synchronized (t) {
            return Core.own(f, new Node(ARRAY, t.slots.copy()));
        }
    }
    /**
     * Finds a tuple or class key by hash. `equal` is the generated key.equals(other) for class
     * keys, or null for structural equality. Mode 0 raises KeyError when the key is missing, 1
     * inserts it, and 2 returns -1.
     */
    public static long fw_map_find_hashed(Object p, long hash, Object key, MethodHandle equal, long mode) throws Fail {
        if (mode == 1 && Core.frozen(p))
            return -1;
        Table t = of(p);
        int[] positions;
        Object[] others;
        synchronized (t) {
            positions = t.candidates(hash);
            others = new Object[positions.length];
            for (int i = 0; i < others.length; ++i)
                Core.retain(others[i] = t.keys.ref(positions[i]));
        }
        try {
            for (int i = 0; i < others.length; ++i) {
                boolean same;
                if (equal == null)
                    same = Strings.same(key, others[i]);
                else
                    try {
                        same = (long) equal.invokeExact(key, others[i]) != 0;
                    } catch (Throwable e) {
                        throw Core.rethrow(e);
                    }
                if (Core.failed())
                    return -1;
                if (same)
                    return positions[i];
            }
        } finally {
            for (Object o : others)
                Core.release(o);
        }
        if (mode == 0) {
            Core.fail("KeyError", "map key not found");
            return -1;
        }
        if (mode == 2)
            return -1;
        synchronized (t) {
            t.addHash(hash);
            return t.append(0, key);
        }
    }
    /** Inserts every item of a sequence into a set built for the item kind. */
    public static void fw_set_add_all(Object p, Object items) throws Fail {
        if (Core.frozen(p))
            return;
        Table t = of(p);
        Slot[] added = Core.items(items);
        synchronized (t) {
            for (Slot item : added) {
                if (t.hashMode == 1) {
                    long h = Strings.hash(item.o);
                    if (fw_map_find_hashed(t, h, item.o, null, 2) < 0)
                        fw_map_find_hashed(t, h, item.o, null, 1);
                } else if (t.find(item.n, item.o) < 0)
                    t.append(item.n, item.o);
            }
        }
    }
    public static void fw_collection_clear(Object p) throws Fail {
        if (Core.frozen(p))
            return;
        Node a = Core.node(p);
        Vec slots, keys = null;
        synchronized (a) {
            slots = a.slots;
            a.slots = new Vec();
            if (a instanceof Table) {
                Table t = (Table) a;
                keys = t.keys;
                t.keys = new Vec();
                t.hashes = new long[0];
                t.index = null;
            }
        }
        slots.releaseAll();
        if (keys != null)
            keys.releaseAll();
    }
}
