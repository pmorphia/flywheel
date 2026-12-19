package flywheel.runtime;

import java.util.ArrayList;
import java.util.Collections;
import java.util.IdentityHashMap;
import java.util.Set;
import java.util.function.Consumer;

/**
 * The cycle collector: synchronous trial deletion over the possible roots (Bacon and Rajan). The
 * JVM would free cycles by itself; this decides when their destructors run and weak references end,
 * and answers the gc module.
 */
public final class Cycles {
    private Cycles() {}
    private static final byte BLACK = 0, GRAY = 1, WHITE = 2;
    /** Possible roots of garbage cycles: containers whose count fell without reaching zero. */
    private static Node head;
    static volatile int count;
    static int threshold = 20000;
    private static int minimum = 20000; // the threshold never drops below this (gc.threshold)
    static volatile int paused;
    static boolean off; // see Core.embed
    private static final Object lock = new Object();

    static void buffer(Node p) {
        if (Core.threads == 0)
            link(p);
        else
            synchronized (lock) {
                if (!p.buffered)
                    link(p);
            }
    }
    @SuppressWarnings("NonAtomicOperationOnVolatileField")
    private static void link(Node p) {
        p.buffered = true;
        p.next = head;
        if (head != null)
            head.previous = p;
        head = p;
        ++count;
    }
    @SuppressWarnings("NonAtomicOperationOnVolatileField")
    static void forget(Node p) {
        synchronized (lock) {
            p.buffered = false;
            if (p.previous != null)
                p.previous.next = p.next;
            else
                head = p.next;
            if (p.next != null)
                p.next.previous = p.previous;
            p.previous = p.next = null;
            --count;
        }
    }
    private static void children(Node p, Consumer<Node> visit) {
        if (p.leaf)
            return;
        visit(p.slots, visit);
        if (p instanceof Table)
            visit(((Table) p).keys, visit);
        if (p instanceof Node.Element && ((Node.Element) p).events != null)
            for (var e : ((Node.Element) p).events)
                if (e.handler instanceof Node)
                    visit.accept((Node) e.handler);
    }
    private static void visit(Vec v, Consumer<Node> visit) {
        for (Object o : v.o)
            if (o instanceof Node && !((Node) o).leaf)
                visit.accept((Node) o);
    }
    static long collect(int limit) {
        var roots = new ArrayList<Node>();
        synchronized (lock) {
            Node p = head;
            for (; p != null && roots.size() < limit; p = p.next)
                roots.add(p);
            head = p;
            if (p != null)
                p.previous = null;
            for (Node r : roots) {
                r.buffered = false;
                r.previous = r.next = null;
            }
            count -= roots.size();
        }
        var touched = new ArrayList<Node>();
        var stack = new ArrayList<Node>();
        Consumer<Node> gray = child -> {
            if (child.color != GRAY) {
                child.color = GRAY;
                child.count = child.refs;
                touched.add(child);
                stack.add(child);
            }
            --child.count;
        };
        for (Node r : roots) {
            if (r.color == GRAY)
                continue;
            r.color = GRAY;
            r.count = r.refs;
            touched.add(r);
            stack.add(r);
            while (!stack.isEmpty())
                children(stack.remove(stack.size() - 1), gray);
        }
        Consumer<Node> black = child -> {
            ++child.count;
            if (child.color != BLACK) {
                child.color = BLACK;
                stack.add(child);
            }
        };
        var pending = new ArrayList<Node>();
        for (Node r : roots) {
            if (r.color != GRAY)
                continue;
            pending.add(r);
            while (!pending.isEmpty()) {
                Node s = pending.remove(pending.size() - 1);
                if (s.color != GRAY)
                    continue;
                if (s.count > 0) {
                    s.color = BLACK;
                    stack.add(s);
                    while (!stack.isEmpty())
                        children(stack.remove(stack.size() - 1), black);
                } else {
                    s.color = WHITE;
                    children(s, pending::add);
                }
            }
        }
        var garbage = new ArrayList<Node>();
        for (Node r : roots) {
            if (r.color != WHITE)
                continue;
            r.color = BLACK;
            pending.add(r);
            while (!pending.isEmpty()) {
                Node s = pending.remove(pending.size() - 1);
                garbage.add(s);
                children(s, child -> {
                    if (child.color == WHITE) {
                        child.color = BLACK;
                        pending.add(child);
                    }
                });
            }
        }
        for (Node p : touched)
            p.color = BLACK;
        // Instances with destructors run them first, while the garbage is intact and held. A
        // destructor may break the cycle or keep objects alive, so this round frees nothing else.
        boolean finalizing = false;
        if (Core.anyDestructors)
            for (Node p : garbage)
                finalizing |= p.kind == Obj.INSTANCE && !p.finalized && Core.destructible(p);
        if (finalizing) {
            for (Node p : garbage)
                Core.retain(p);
            for (Node p : garbage)
                if (p.kind == Obj.INSTANCE && !p.finalized && Core.destructible(p))
                    Core.runDestructors(p);
            for (Node p : garbage)
                Core.release(p);
            return 0;
        }
        // Break edges inside the garbage without releasing; what it still refers to is released.
        Set<Object> dead = Collections.newSetFromMap(new IdentityHashMap<>());
        dead.addAll(garbage);
        for (Node p : garbage) {
            cut(p.slots, dead);
            if (p instanceof Table)
                cut(((Table) p).keys, dead);
            if (p instanceof Node.Element && ((Node.Element) p).events != null)
                for (var e : ((Node.Element) p).events)
                    if (dead.contains(e.handler))
                        e.handler = null;
        }
        for (Node p : garbage) {
            p.refs = 1;
            p.finalized = true;
            Core.release(p);
        }
        threshold = Math.max(minimum, count * 2);
        return garbage.size();
    }
    private static void cut(Vec v, Set<Object> dead) {
        for (int i = 0; i < v.o.length; ++i)
            if (v.o[i] instanceof Node && dead.contains(v.o[i]))
                v.o[i] = null;
    }

    public static long fw_gc_collect() throws Fail {
        return Core.threads != 0 ? 0 : collect(Integer.MAX_VALUE);
    }
    public static long fw_gc_pending() {
        return count;
    }
    public static void fw_gc_pause() {
        synchronized (lock) {
            ++paused;
        }
    }
    public static void fw_gc_resume() {
        synchronized (lock) {
            if (paused > 0)
                --paused;
        }
    }
    public static long fw_gc_paused() {
        return paused > 0 ? 1 : 0;
    }
    public static long fw_gc_step(double seconds) throws Fail {
        if (Core.threads != 0)
            return 0;
        long deadline = System.nanoTime() + (long) (Math.max(0, Math.min(seconds, 1e9)) * 1e9);
        long freed = 0;
        for (int remaining = count; remaining > 0; remaining -= 256) {
            freed += collect(Math.min(remaining, 256));
            if (Core.failed() || System.nanoTime() >= deadline)
                break;
        }
        return freed;
    }
    public static long fw_gc_threshold(long roots) {
        long previous = minimum;
        if (roots > 0)
            threshold = minimum = (int) Math.min(roots, Integer.MAX_VALUE);
        return previous;
    }
}
