package flywheel.runtime;

import java.lang.invoke.MethodHandle;
import java.lang.invoke.MethodHandles;
import java.lang.invoke.VarHandle;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.HashMap;
import java.util.IdentityHashMap;

/**
 * Reference counts, frames, errors, instances, and slots. Methods named fw_* are what generated
 * code calls; they mirror the functions of the native runtime (runtime/runtime.cpp). One that
 * declares `throws Fail` is called through a wrapper that records the failure as the pending error.
 */
public final class Core {
    private Core() {}

    // Threads -------------------------------------------------------------------------------------
    /** Threads spawned by the program. While it is 0, objects need no locks or atomic counts. */
    static volatile int threads;
    private static final VarHandle REFS, THREADS, FAILING, LIVE;
    static {
        try {
            var lookup = MethodHandles.lookup();
            REFS = lookup.findVarHandle(Obj.class, "refs", int.class);
            THREADS = lookup.findStaticVarHandle(Core.class, "threads", int.class);
            FAILING = lookup.findStaticVarHandle(Core.class, "failing", int.class);
            LIVE = lookup.findStaticVarHandle(Core.class, "live", long.class);
        } catch (ReflectiveOperationException e) {
            throw new ExceptionInInitializerError(e);
        }
    }
    static void threadStarts() {
        THREADS.getAndAdd(1);
    }
    static void threadEnds() {
        THREADS.getAndAdd(-1);
    }
    /**
     * The program runs inside a Java application, whose threads may all call it: as if threads of
     * its own were always running. Garbage cycles are then left to the JVM.
     */
    static void embed() {
        Cycles.off = true;
        threadStarts();
    }

    // Reference counts ----------------------------------------------------------------------------
    private static long live;

    static void born() {
        if (threads == 0)
            ++live;
        else
            LIVE.getAndAdd(1L);
    }
    public static long fw_live_objects() {
        return live;
    }
    static void retain(Object o) {
        if (o instanceof Obj) {
            Obj p = (Obj) o;
            if (threads == 0)
                ++p.refs;
            else
                REFS.getAndAdd(p, 1);
        }
    }
    static void release(Object o) {
        if (!(o instanceof Obj))
            return;
        Obj p = (Obj) o;
        if (p instanceof Node) {
            Node q = (Node) p;
            if (anyDestructors && q.kind == Obj.INSTANCE && !q.finalized && q.refs == 1 && destructible(q))
                // The last reference: run the destructors while the instance is still whole. One
                // that stores `this` somewhere keeps it alive; it is then freed later without them.
                runDestructors(q);
            if (!q.buffered && q.refs > 1 && !Cycles.off && q.mayFormCycles())
                Cycles.buffer(q);
        }
        int before;
        if (threads == 0)
            before = p.refs--;
        else
            before = (int) REFS.getAndAdd(p, -1);
        if (before == 1)
            destroy(p);
    }
    private static final int DEEP = 400;
    private static final class Dying {
        int depth;
        final ArrayList<Node> later = new ArrayList<>();
    }
    private static final ThreadLocal<Dying> dying = ThreadLocal.withInitial(Dying::new);

    private static void destroy(Obj p) {
        if (threads == 0)
            --live;
        else
            LIVE.getAndAdd(-1L);
        if (p.weak != null)
            synchronized (p.weak) {
                p.weak.target = null;
            }
        if (p instanceof Node) {
            // Long chains (linked lists) are taken apart in a loop rather than by recursion.
            Dying state = dying.get();
            if (state.depth >= DEEP) {
                state.later.add((Node) p);
                return;
            }
            ++state.depth;
            try {
                dismantle((Node) p);
                if (state.depth == 1)
                    while (!state.later.isEmpty())
                        dismantle(state.later.remove(state.later.size() - 1));
            } finally {
                --state.depth;
            }
        }
    }
    static void dismantle(Node p) {
        if (p.buffered)
            Cycles.forget(p);
        if (p instanceof Node.Element) {
            var e = (Node.Element) p;
            for (int i = 0; i < e.slots.size; ++i)
                if (e.slots.ref(i) instanceof Node.Element) {
                    var child = (Node.Element) e.slots.ref(i);
                    if (child.parent == e)
                        child.parent = null;
                }
            if (e.events != null)
                for (var event : e.events)
                    release(event.handler);
        } else if (p instanceof Node.Rare) {
            var r = (Node.Rare) p;
            if (r.resource != null)
                try {
                    r.resource.close();
                } catch (Exception ignored) {
                    // as a native destructor: nothing can be reported here
                }
        } else if (p instanceof Table)
            ((Table) p).keys.releaseAll();
        p.slots.releaseAll();
    }

    // Destructors by class, most derived first; registered before the program runs.
    private static final class Destructor {
        MethodHandle code;
        String name;
    }
    private static final IdentityHashMap<String, ArrayList<Destructor>> destructors = new IdentityHashMap<>();
    static boolean anyDestructors;

    static boolean destructible(Node p) {
        return p.type != null && destructors.containsKey(p.type.name);
    }
    public static void fw_register_destructor(String id, MethodHandle code, String name) {
        var d = new Destructor();
        d.code = code;
        d.name = name;
        destructors.computeIfAbsent(id.intern(), k -> new ArrayList<>()).add(d);
        anyDestructors = true;
    }
    static void runDestructors(Node p) {
        p.finalized = true;
        State s = state();
        String type = s.type;
        Object value = s.value;
        Trace trace = s.trace;
        boolean pending = s.pending;
        s.type = "";
        s.value = null;
        s.trace = new Trace();
        if (pending)
            s.pend(false);
        for (var d : destructors.get(p.type.name)) {
            try {
                d.code.invokeExact((Object) p);
            } catch (Throwable t) {
                throw rethrow(t);
            }
            if (s.value != null) {
                String text = thrownText(s.value, null);
                Out.error("Flywheel: error in the destructor of " + d.name + ": " +
                          (text.isEmpty() ? s.type : text) + "\n");
                s.clear();
            }
        }
        s.type = type;
        s.value = value;
        s.trace = trace;
        if (pending)
            s.pend(true);
    }
    static RuntimeException rethrow(Throwable t) {
        if (t instanceof RuntimeException)
            return (RuntimeException) t;
        if (t instanceof Error)
            throw (Error) t;
        return new RuntimeException(t);
    }

    // Frames --------------------------------------------------------------------------------------
    static <T extends Obj> T own(Frame f, T p) {
        f.add(p);
        return p;
    }
    static Str string(Frame f, String text) {
        Str s = new Str(text);
        f.add(s);
        return s;
    }
    static Str string(Frame f, StringBuilder text) {
        return string(f, text.toString());
    }
    static Node node(Frame f, int kind) {
        Node n = Node.make(kind);
        f.add(n);
        return n;
    }
    public static Frame fw_frame() {
        return new Frame();
    }
    public static void fw_sweep(Frame f) {
        f.sweep();
        // Statement boundaries are safe points: every live reference is rooted or frame-owned.
        if (Cycles.count > Cycles.threshold && threads == 0 && Cycles.paused == 0)
            Cycles.collect(Integer.MAX_VALUE);
    }
    public static void fw_drop(Frame f) {
        f.sweep();
    }
    /** fw_store: the new value of a variable that held `old`. */
    public static Object store(Object old, Object value) {
        retain(value);
        release(old);
        return value;
    }
    /** Releases a variable as its function returns. */
    public static void let_go(Object a, Object b) {
        let_go(a);
        let_go(b);
    }
    public static void let_go(Object a, Object b, Object c) {
        let_go(a);
        let_go(b);
        let_go(c);
    }
    public static void let_go(Object a, Object b, Object c, Object d) {
        let_go(a);
        let_go(b);
        let_go(c);
        let_go(d);
    }
    // Inside a Java application the functions of the program are called after its top-level code
    // ends, so its globals stay.
    public static void let_go_global(Object a) {
        if (!Launch.embedded())
            let_go(a);
    }
    public static void let_go_global(Object a, Object b) {
        let_go_global(a);
        let_go_global(b);
    }
    public static void let_go_global(Object a, Object b, Object c) {
        let_go_global(a);
        let_go_global(b, c);
    }
    public static void let_go_global(Object a, Object b, Object c, Object d) {
        let_go_global(a, b);
        let_go_global(c, d);
    }
    public static void let_go(Object old) {
        release(old);
    }
    public static void fw_retain(Object o) {
        retain(o);
    }
    public static Object fw_keep(Frame f, Object o) {
        if (o instanceof Obj) {
            retain(o);
            f.add(o);
        }
        return o;
    }
    public static Object fw_adopt(Frame f, Object o) {
        if (o instanceof Obj)
            f.add(o);
        return o;
    }
    public static Obj fw_literal(Frame f, String text, long length) {
        return string(f, text);
    }

    // Errors --------------------------------------------------------------------------------------
    /** How many threads have a pending error: the check after a call is one field read. */
    static int failing;

    /** The check sites an error has passed, innermost first. */
    static final class Trace {
        private static final int LIMIT = 1 << 20;
        int[] sites = new int[8];
        int count, dropped;
        void add(int site) {
            if (count == LIMIT) {
                ++dropped;
                return;
            }
            if (count == sites.length)
                sites = Arrays.copyOf(sites, count * 2);
            sites[count++] = site;
        }
    }
    static final class State {
        String type = "";
        Object value;
        boolean pending;
        Trace trace = new Trace();

        void pend(boolean on) {
            if (pending != on) {
                pending = on;
                FAILING.getAndAdd(on ? 1 : -1);
            }
        }
        void clear() {
            // a caught value keeps its traceback for a rethrow
            if (value instanceof Node && trace.count > 0)
                traceOf((Node) value, Arrays.copyOf(trace.sites, trace.count));
            trace.count = trace.dropped = 0;
            Object old = value;
            value = null;
            type = "";
            pend(false);
            release(old);
        }
        void set(String type, Object value) {
            retain(value);
            clear();
            this.type = type;
            this.value = value;
            pend(value != null);
            int[] kept = value instanceof Node ? traceOf((Node) value, null) : null;
            if (kept != null) {
                trace.sites = Arrays.copyOf(kept, Math.max(kept.length, 8));
                trace.count = kept.length;
            }
        }
    }
    private static final java.util.WeakHashMap<Node, int[]> instanceTraces = new java.util.WeakHashMap<>();

    private static int[] traceOf(Node value, int[] sites) {
        if (value instanceof Node.Rare) {
            var r = (Node.Rare) value;
            return sites == null ? r.trace : (r.trace = sites);
        }
        synchronized (instanceTraces) {
            if (sites != null)
                instanceTraces.put(value, sites);
            return instanceTraces.get(value);
        }
    }
    private static final ThreadLocal<State> states = ThreadLocal.withInitial(State::new);

    static State state() {
        return states.get();
    }
    public static boolean failed() {
        return failing != 0 && states.get().pending;
    }
    public static long fw_error_pending() {
        return failed() ? 1 : 0;
    }
    static void fail(String type, String message) {
        fail(type, message, null);
    }
    static void fail(String type, String message, Throwable cause) {
        var p = new Node.Rare(Obj.ERROR);
        p.text = message;
        p.errorType = type;
        p.cause = cause;
        state().set(type, p);
        release(p);
    }
    /** Called by the wrapper around a runtime function that threw. */
    public static void caught(Throwable t) {
        if (t instanceof Fail)
            fail(((Fail) t).type, ((Fail) t).text);
        else if (!(t instanceof Thrown))
            fail("RuntimeError", Text.bytes(t.getMessage() == null ? t.toString() : t.getMessage()));
    }
    /** A callback left its error pending; the runtime function around it stops. */
    static final class Thrown extends RuntimeException {
        private static final long serialVersionUID = 1;
        Thrown() {
            super(null, null, false, false);
        }
    }
    static void check() {
        if (failed())
            throw new Thrown();
    }
    public static void fw_panic(String message, String type) {
        fail(type, message);
    }
    public static void fw_assert(long ok, Obj message) {
        if (ok == 0)
            fail("AssertionError", "assertion failed: " + message.text);
    }
    public static long fw_error_matches(String type) {
        State s = state();
        return s.value != null && (type.equals("Error") || s.type.equals(type)) ? 1 : 0;
    }
    public static long fw_error_matches_name(String name) {
        State s = state();
        return s.value != null && (name.equals("Error") || Text.sourceType(s.type).equals(name)) ? 1 : 0;
    }
    public static void fw_throw(String type, Object value) {
        if (type.equals("Error") && value instanceof Node.Rare && ((Obj) value).kind == Obj.ERROR &&
            !((Node.Rare) value).errorType.isEmpty()) {
            var r = (Node.Rare) value;
            state().set(r.errorType, r.slots.size == 0 ? r : r.slots.ref(0));
        } else
            state().set(type, value);
    }
    public static void trace(int site) {
        state().trace.add(site);
    }
    /** The common end of a failed check: note the place, and release the statement's values. */
    public static void unwind(Frame f, int site) {
        state().trace.add(site);
        fw_sweep(f);
    }
    /**
     * The message of a thrown value: the string `message` field of an instance, else the value's
     * own text. `found[0]` reports whether it has a message at all.
     */
    static String thrownText(Object value, boolean[] found) {
        if (found != null)
            found[0] = true;
        if (value instanceof Node && ((Node) value).kind == Obj.INSTANCE) {
            Node p = (Node) value;
            if (p.type != null)
                for (int i = 0; i < p.type.fields.length && i < p.slots.size; ++i)
                    if (p.type.fields[i].equals("message") && p.slots.ref(i) instanceof Str)
                        return ((Str) p.slots.ref(i)).text;
            if (found != null)
                found[0] = false;
        }
        return value instanceof Obj ? ((Obj) value).text : value == null ? "" : Text.bytes(value.toString());
    }
    /** The `docs` link of a thrown instance, or "". */
    static String thrownDocs(Object value) {
        if (value instanceof Node && ((Node) value).kind == Obj.INSTANCE && ((Node) value).type != null) {
            Node p = (Node) value;
            for (int i = 0; i < p.type.fields.length && i < p.slots.size; ++i)
                if (p.type.fields[i].equals("docs") && p.slots.ref(i) instanceof Str)
                    return ((Str) p.slots.ref(i)).text;
        }
        return "";
    }
    public static void fw_error_report() {
        if (Launch.embedded())
            return; // Launch.start throws it
        Report.uncaught();
    }
    public static Object fw_error_value(Frame f) {
        State s = state();
        Object value = s.value;
        retain(value);
        s.clear();
        return fw_adopt(f, value);
    }
    public static Obj fw_error_take(Frame f) {
        State s = state();
        var p = new Node.Rare(Obj.ERROR);
        p.errorType = s.type;
        boolean[] has = {true};
        String text = thrownText(s.value, has);
        boolean field = has[0] && s.value instanceof Node && ((Node) s.value).kind == Obj.INSTANCE;
        p.text = s.value != null && (!text.isEmpty() || field)
            ? text : "exception of type " + Text.shownType(s.type);
        if (s.value instanceof Node.Rare)
            p.cause = ((Node.Rare) s.value).cause;
        retain(s.value);
        p.slots.addRef(s.value);
        s.clear();
        return own(f, p);
    }
    public static void fw_error_restore(Node p) {
        state().set(((Node.Rare) p).errorType, p.slots.ref(0));
    }
    public static Obj fw_error_message(Frame f, Obj p) {
        return string(f, p.text);
    }
    public static Obj fw_error_new(Frame f, Obj message, String type) {
        var p = new Node.Rare(Obj.ERROR);
        p.text = message.text;
        p.errorType = type;
        return own(f, p);
    }
    public static Obj fw_error_named(Frame f, Obj name, Obj message) throws Fail {
        if (name.text.isEmpty())
            throw new Fail("throw needs a non-empty error name", "ValueError");
        return fw_error_new(f, message, name.text);
    }
    public static Obj fw_error_name(Frame f, Obj p) {
        return string(f, p instanceof Node.Rare && p.kind == Obj.ERROR
            ? Text.sourceType(((Node.Rare) p).errorType) : "Error");
    }

    // Instances -----------------------------------------------------------------------------------
    private static final HashMap<String, Node.ClassInfo> classes = new HashMap<>();
    private static final HashMap<String, String> registry = new HashMap<>();

    static Node.ClassInfo info(String id, String fields) {
        synchronized (classes) {
            return classes.computeIfAbsent(id, k ->
                new Node.ClassInfo(id, fields.isEmpty() ? new String[0] : fields.split(",")));
        }
    }
    public static void fw_register_class(String name, String id) {
        registry.put(name, id.intern());
    }
    private static Node.ClassInfo last;

    public static Obj fw_instance(Frame f, long count, String id, String name, String fields) {
        Node.ClassInfo info = last;
        if (info == null || info.name != id)
            last = info = info(id, fields);
        Node p = new Node(Obj.INSTANCE, info.kinds.length >= count
            ? new Vec((int) count, info.kinds) : new Vec((int) count));
        p.type = info;
        p.text = name;
        f.add(p);
        return p;
    }
    public static Obj fw_instance_leaf(Frame f, long count, String id, String name, String fields) {
        Obj p = fw_instance(f, count, id, name, fields);
        ((Node) p).leaf = true;
        return p;
    }
    /** An instance of a builtin class (web.request, os.result, ...) made by the runtime. */
    static Node instance(Frame f, String name, String fields) {
        String id = registry.getOrDefault(name, name);
        Node p = (Node) fw_instance(f, 0, id, name, fields);
        p.slots = new Vec();
        return p;
    }
    public static String fw_class_id(Object o) {
        return o instanceof Node && ((Node) o).type != null ? ((Node) o).type.name : null;
    }
    public static Obj fw_new(Frame f, long count, long kind) throws Fail {
        if (count < 0)
            throw new Fail("negative object size");
        if (count > Integer.MAX_VALUE - 16)
            throw new Fail("collection is too large");
        Node p = Node.make((int) kind);
        p.slots = new Vec((int) count);
        return own(f, p);
    }

    // Slots ---------------------------------------------------------------------------------------
    static Fail bounds() {
        return new Fail("index out of bounds", "IndexError");
    }
    static Vec slots(Object p, long index) {
        if (p instanceof Node) {
            Vec v = ((Node) p).slots;
            if (index >= 0 && index < v.size)
                return v;
        }
        throw bounds();
    }
    static Node node(Object p) {
        if (p instanceof Node)
            return (Node) p;
        throw new Fail(p == null ? "null collection" : "expected a collection");
    }
    /** Records a ValueError and returns true when `p` is a frozen collection. */
    static boolean frozen(Object p) {
        if (!(p instanceof Node) || !((Node) p).frozen)
            return false;
        int kind = ((Node) p).kind;
        fail("ValueError", "cannot modify a frozen " +
             (kind == Obj.MAP ? "map" : kind == Obj.SET ? "set" : "array"));
        return true;
    }
    public static long fw_get_int(Object p, long i) throws Fail {
        Vec v = slots(p, i);
        long[] n = v.n;
        return i < n.length ? n[(int) i] : 0;
    }
    public static double fw_get_real(Object p, long i) throws Fail {
        Vec v = slots(p, i);
        long[] n = v.n;
        return i < n.length ? Double.longBitsToDouble(n[(int) i]) : 0;
    }
    public static Object fw_get_object(Object p, long i) throws Fail {
        if (threads != 0)
            synchronized (node(p)) {
                // Another thread may replace the slot and release its value while the caller uses
                // this borrowed reference, so it is kept for the next 256 borrowed reads.
                return Borrowed.keep(slots(p, i).ref((int) i));
            }
        Object[] o = slots(p, i).o;
        return i < o.length ? o[(int) i] : null;
    }
    public static Object fw_get_kept(Frame f, Object p, long i) throws Fail {
        if (threads != 0)
            synchronized (node(p)) {
                return fw_keep(f, slots(p, i).ref((int) i));
            }
        Object[] o = slots(p, i).o;
        return i < o.length ? fw_keep(f, o[(int) i]) : null;
    }
    public static void fw_set_int(Object p, long i, long value, long kind) throws Fail {
        if (frozen(p))
            return;
        if (threads != 0)
            synchronized (node(p)) {
                slots(p, i).setNumber((int) i, value, (int) kind);
            }
        else
            slots(p, i).setNumber((int) i, value, (int) kind);
    }
    public static void fw_set_real(Object p, long i, double value) throws Fail {
        fw_set_int(p, i, Double.doubleToRawLongBits(value), Slot.REAL);
    }
    public static void fw_set_object(Object p, long i, Object value) throws Fail {
        if (frozen(p))
            return;
        Object old;
        if (threads != 0)
            synchronized (node(p)) {
                Vec v = slots(p, i);
                retain(value);
                old = v.setRef((int) i, value);
            }
        else {
            Vec v = slots(p, i);
            retain(value);
            old = v.setRef((int) i, value);
        }
        release(old);
    }
    public static void fw_array_push_int(Object p, long value, long kind) throws Fail {
        if (frozen(p))
            return;
        if (threads != 0)
            synchronized (node(p)) {
                node(p).slots.addNumber(value, (int) kind);
            }
        else
            node(p).slots.addNumber(value, (int) kind);
    }
    public static void fw_array_push_real(Object p, double value) throws Fail {
        fw_array_push_int(p, Double.doubleToRawLongBits(value), Slot.REAL);
    }
    public static void fw_array_push_object(Object p, Object value) throws Fail {
        if (frozen(p))
            return;
        Node a = node(p);
        retain(value);
        if (threads != 0)
            synchronized (a) {
                a.slots.addRef(value);
            }
        else
            a.slots.addRef(value);
    }
    private static Slot pop(Object p) {
        Node a = node(p);
        synchronized (a) {
            if (a.slots.size == 0)
                throw new Fail("pop from empty array", "IndexError");
            return a.slots.remove(a.slots.size - 1);
        }
    }
    public static long fw_array_pop_int(Object p) throws Fail {
        return frozen(p) ? 0 : pop(p).n;
    }
    public static double fw_array_pop_real(Object p) throws Fail {
        return frozen(p) ? 0 : Double.longBitsToDouble(pop(p).n);
    }
    public static Object fw_array_pop_object(Frame f, Object p) throws Fail {
        return frozen(p) ? null : fw_adopt(f, pop(p).o);
    }
    public static long fw_length(Object p) throws Fail {
        if (p instanceof Str)
            return ((Str) p).length();
        if (p == null)
            throw new Fail("null length");
        if (threads != 0)
            synchronized (node(p)) {
                return node(p).slots.size;
            }
        return node(p).slots.size;
    }
    public static void fw_check_length(Object items, long count) throws Fail {
        if (items == null)
            throw new Fail("cannot destructure null", "ValueError");
        int size = node(items).slots.size;
        if (size != count)
            throw new Fail("cannot destructure " + size + " element(s) into " + count + " name(s)", "ValueError");
    }
    /** A copy of a collection's slots, to walk without its lock. References stay borrowed. */
    static Slot[] items(Object p) {
        Node a = node(p);
        synchronized (a) {
            Slot[] out = new Slot[a.slots.size];
            for (int i = 0; i < out.length; ++i)
                out[i] = a.slots.get(i);
            return out;
        }
    }
    static Slot boxed(Object box) {
        Node b = node(box);
        synchronized (b) {
            if (b.slots.size == 0)
                throw bounds();
            return b.slots.get(0);
        }
    }
    static String text(Object o) {
        if (!(o instanceof Str))
            throw new Fail("expected string");
        return ((Str) o).text;
    }
    /** Values another thread could release while this one uses them stay counted for a while. */
    static final class Borrowed {
        private final Object[] items = new Object[256];
        private int next;
        private static final ThreadLocal<Borrowed> all = ThreadLocal.withInitial(Borrowed::new);
        static Object keep(Object o) {
            if (o instanceof Obj) {
                Borrowed b = all.get();
                retain(o);
                Object old = b.items[b.next];
                b.items[b.next] = o;
                b.next = (b.next + 1) & 255;
                release(old);
            }
            return o;
        }
        static void clear() {
            Borrowed b = all.get();
            for (int i = 0; i < 256; ++i) {
                Object old = b.items[i];
                b.items[i] = null;
                release(old);
            }
        }
    }

    // Closures and weak references ----------------------------------------------------------------
    public static Obj fw_closure_new(Frame f, MethodHandle code, long captures) {
        var p = new Node.Rare(Obj.CLOSURE);
        p.code = code;
        p.slots = new Vec((int) captures);
        return own(f, p);
    }
    public static MethodHandle fw_closure_code(Object closure) throws Fail {
        if (!(closure instanceof Node.Rare) || ((Obj) closure).kind != Obj.CLOSURE)
            throw new Fail("called a null function value", "RuntimeError");
        return ((Node.Rare) closure).code;
    }
    public static Obj fw_weak_new(Frame f, Object target) {
        var p = new Node.Rare(Obj.WEAK);
        if (target instanceof Obj) {
            Obj t = (Obj) target;
            synchronized (t) {
                if (t.weak == null) {
                    t.weak = new Obj.WeakCell();
                    t.weak.target = t;
                }
            }
            p.link = t.weak;
        }
        return own(f, p);
    }
    public static Object fw_weak_get(Frame f, Object weak) throws Fail {
        if (weak == null)
            throw new Fail("weak reference is null", "CastError");
        var link = ((Node.Rare) weak).link;
        if (link == null)
            return null;
        synchronized (link) {
            Obj target = link.target;
            if (target == null)
                return null;
            // Take a reference only while the target is still alive (its count above zero).
            for (int n = target.refs; ; n = target.refs) {
                if (n <= 0)
                    return null;
                if (REFS.compareAndSet(target, n, n + 1))
                    break;
            }
            f.add(target);
            return target;
        }
    }

    // Hot reload needs the native compiler at run time; a jar is never reloaded.
    public static long fw_hot_reload() {
        return 0;
    }
    public static long fw_hot_enabled() {
        return 0;
    }
}
