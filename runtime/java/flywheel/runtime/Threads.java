package flywheel.runtime;

import java.lang.invoke.MethodHandle;
import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.concurrent.locks.ReentrantLock;

/** The thread module: tasks, mutexes, and channels. */
public final class Threads {
    private Threads() {}
    static final long STACK = 64L << 20;

    private static final class Task implements AutoCloseable {
        Thread worker;
        Object closure, error;
        final Node result = new Node(Obj.BOX, new Vec(1));
        String errorType = "";
        volatile boolean done;

        void join() {
            boolean interrupted = false;
            while (worker.isAlive())
                try {
                    worker.join();
                } catch (InterruptedException e) {
                    interrupted = true;
                }
            if (interrupted)
                Thread.currentThread().interrupt();
        }
        @Override public void close() {
            if (worker != Thread.currentThread())
                join();
            Core.release(closure);
            Core.release(result);
            Core.release(error);
        }
    }
    static <T> T resource(Object o, Class<T> type, String name) {
        if (o instanceof Node.Rare && type.isInstance(((Node.Rare) o).resource))
            return type.cast(((Node.Rare) o).resource);
        throw new Fail("expected " + name, "RuntimeError");
    }
    /** Runs runner(closure, result) on a new thread; join re-raises the error it ends with. */
    public static Obj fw_thread_spawn(Frame f, Object closure, MethodHandle runner) throws Fail {
        Task task = new Task();
        Core.retain(closure);
        task.closure = closure;
        Core.threadStarts();
        task.worker = new Thread(null, () -> {
            try {
                try {
                    runner.invokeExact(closure, (Object) task.result);
                } catch (Throwable t) {
                    if (t instanceof StackOverflowError)
                        Report.overflow();
                    Core.caught(t);
                }
                Core.State s = Core.state();
                if (s.value != null) {
                    task.errorType = s.type;
                    task.error = s.value;
                    Core.retain(task.error);
                    s.clear();
                }
                Core.Borrowed.clear();
            } finally {
                task.done = true;
                Core.threadEnds();
            }
        }, "flywheel-task", STACK);
        task.worker.setDaemon(true);
        task.worker.start();
        return Files.resource(f, "thread.task", task);
    }
    /** Tasks nobody joins (`spawn call` as a statement): the program waits for them as it ends. */
    private static ArrayList<Node.Rare> detached = new ArrayList<>();

    public static void fw_thread_detach(Object task) {
        Core.retain(task);
        synchronized (Threads.class) {
            detached.add((Node.Rare) task);
        }
    }
    public static void fw_thread_wait_all() {
        if (Launch.embedded()) {
            // The application goes on while the tasks run, and their errors are still shown.
            Thread t = new Thread(null, Threads::waitAll, "flywheel tasks", STACK);
            t.setDaemon(true);
            t.start();
        } else
            waitAll();
    }
    private static void waitAll() {
        for (;;) {
            ArrayList<Node.Rare> tasks;
            synchronized (Threads.class) {
                tasks = detached;
                detached = new ArrayList<>();
            }
            if (tasks.isEmpty())
                return;
            for (var o : tasks) {
                Task task = (Task) o.resource;
                task.join();
                if (task.error != null) {
                    String text = Core.thrownText(task.error, null);
                    Out.error("Flywheel runtime error in a spawned task: " + Text.shownType(task.errorType) + ": " +
                              (text.isEmpty() ? "exception" : text) + "\n" +
                              Report.learnMore(Report.docs(task.errorType, task.error, text)));
                }
                Core.release(o);
            }
        }
    }
    /** Waits for the task and returns its result box, or re-raises the task's error. */
    public static Object fw_thread_join(Frame f, Object o) throws Fail {
        Task task = resource(o, Task.class, "thread.task");
        if (task.worker == Thread.currentThread())
            throw new Fail("a task cannot join itself", "RuntimeError");
        task.join();
        if (task.error != null) {
            Core.state().set(task.errorType, task.error);
            return null;
        }
        return Core.fw_keep(f, task.result);
    }
    public static long fw_thread_done(Object o) throws Fail {
        return resource(o, Task.class, "thread.task").done ? 1 : 0;
    }
    public static long fw_active_threads() {
        return Core.threads;
    }
    public static long fw_thread_cores() {
        return Runtime.getRuntime().availableProcessors();
    }
    private static final class Mutex extends ReentrantLock implements AutoCloseable {
        private static final long serialVersionUID = 1;
        @Override public void close() {}
    }
    public static Obj fw_thread_mutex(Frame f) {
        return Files.resource(f, "thread.mutex", new Mutex());
    }
    /** 0 lock, 1 unlock, 2 try_lock. */
    public static long fw_mutex_operation(Object o, long operation) throws Fail {
        Mutex m = resource(o, Mutex.class, "thread.mutex");
        if (operation == 0)
            m.lock();
        else if (operation == 2)
            return !m.isHeldByCurrentThread() && m.tryLock() ? 1 : 0;
        else if (m.isHeldByCurrentThread())
            m.unlock();
        return 1;
    }
    private static final class Channel implements AutoCloseable {
        final ArrayDeque<Slot> items = new ArrayDeque<>();
        long capacity; // 0 is unbounded
        boolean closed;

        void pause() {
            try {
                wait();
            } catch (InterruptedException e) {
                throw new Fail("interrupted while waiting on a channel", "RuntimeError");
            }
        }
        @Override public void close() {
            for (Slot s : items)
                Core.release(s.o);
            items.clear();
        }
    }
    private static Channel channel(Object o) {
        return resource(o, Channel.class, "thread.channel");
    }
    public static Obj fw_channel_new(Frame f, long capacity) throws Fail {
        if (capacity < 0)
            throw new Fail("channel capacity must be non-negative", "RuntimeError");
        Channel c = new Channel();
        c.capacity = capacity;
        return Files.resource(f, "thread.channel", c);
    }
    /** Sends the value in slot 0 of `box`, waiting while a bounded channel is full. */
    public static void fw_channel_send(Object o, Object box) throws Fail {
        Channel c = channel(o);
        Slot value = Core.boxed(box);
        synchronized (c) {
            while (!c.closed && c.capacity > 0 && c.items.size() >= c.capacity)
                c.pause();
            if (c.closed)
                throw new Fail("send on a closed channel", "RuntimeError");
            Core.retain(value.o);
            c.items.add(value);
            c.notifyAll();
        }
    }
    /**
     * A one-slot box holding the next value; null when the channel is closed and drained, or
     * (without `wait`) when nothing is available.
     */
    public static Object fw_channel_receive(Frame f, Object o, long wait) throws Fail {
        Channel c = channel(o);
        synchronized (c) {
            while (wait != 0 && !c.closed && c.items.isEmpty())
                c.pause();
            if (c.items.isEmpty())
                return null;
            Slot value = c.items.remove();
            Node box = Core.node(f, Obj.BOX);
            box.slots.add(value);
            Core.release(value.o);
            c.notifyAll();
            return box;
        }
    }
    public static void fw_channel_close(Object o) throws Fail {
        Channel c = channel(o);
        synchronized (c) {
            c.closed = true;
            c.notifyAll();
        }
    }
}
