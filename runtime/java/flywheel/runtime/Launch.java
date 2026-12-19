package flywheel.runtime;

import java.lang.invoke.MethodHandle;

/** Starts programs, and converts values where Java code calls into them. */
public final class Launch {
    private Launch() {}
    private static volatile Thread program;
    private static boolean embedded;

    /** The entry point of a program of its own: `java -jar`. Its code runs on a deep stack. */
    public static void main(MethodHandle code, String[] arguments) {
        int[] status = {1};
        Thread t = new Thread(null, () -> {
            try {
                status[0] = (int) code.invokeExact(arguments.length + 1, (Object) all(arguments));
            } catch (StackOverflowError e) {
                Report.overflow();
            } catch (Throwable e) {
                Out.flush();
                e.printStackTrace();
            }
            Out.flush();
        }, "main", 512L << 20);
        program = t;
        t.start();
        boolean interrupted = false;
        while (t.isAlive())
            try {
                t.join();
            } catch (InterruptedException e) {
                interrupted = true;
            }
        if (interrupted)
            Thread.currentThread().interrupt();
        Out.flush();
        // Threads of Java libraries (a window, a timer) keep a finished program open, as in Java.
        if (status[0] != 0)
            System.exit(status[0]);
    }
    private static String[] all(String[] arguments) {
        String[] out = new String[arguments.length + 1];
        out[0] = "program";
        System.arraycopy(arguments, 0, out, 1, arguments.length);
        return out;
    }
    /** Runs the top-level code inside a Java application, on the calling thread. */
    public static void start(MethodHandle code, String[] arguments) {
        enter();
        int status;
        try {
            status = (int) code.invokeExact(arguments.length + 1, (Object) all(arguments));
        } catch (Throwable t) {
            throw Core.rethrow(t);
        }
        Out.flush();
        if (status != 0 && Core.failed())
            throw Report.take();
    }
    /** Java code is calling a function of the program. */
    public static void enter() {
        if (Thread.currentThread() != program)
            embed();
    }
    private static synchronized void embed() {
        if (!embedded) {
            embedded = true;
            Core.embed();
        }
    }
    static boolean embedded() {
        return embedded;
    }
    /** After such a call: its error, if it ended with one, becomes a Java exception. */
    public static void leave() {
        if (Core.failed())
            throw Report.take();
    }

    // Strings cross as java.lang.String; other Flywheel values as they are.
    public static Object in(String s) {
        return s == null ? null : new Str(Text.bytes(s));
    }
    public static void let_go(Object o) {
        Core.release(o);
    }
    /** Takes a function's owned result. */
    public static String out(Object o) {
        String s = o instanceof Str ? Text.unicode(((Str) o).text) : null;
        Core.release(o);
        return s;
    }
    /** A borrowed string, passed to a Java method. */
    public static String string(Object o) {
        return o instanceof Str ? Text.unicode(((Str) o).text) : null;
    }
    /** A string a Java method returned. */
    public static Object string(String s, Frame f) {
        return s == null ? null : Core.string(f, Text.bytes(s));
    }
    /** A value passed where a Java method takes any Object. */
    public static Object object(Object o) {
        return o instanceof Str ? Text.unicode(((Str) o).text) : o;
    }
    /** An Object a Java method returned. */
    public static Object object(Frame f, Object o) {
        return o instanceof String ? Core.string(f, Text.bytes((String) o)) : o;
    }
    /** A Java method threw: the error is named after the exception's class. */
    public static void thrown(Throwable t) {
        if (t instanceof StackOverflowError)
            throw (Error) t;
        if (t instanceof FlywheelError)
            Core.fail(Text.bytes(((FlywheelError) t).type), Text.bytes(((FlywheelError) t).text), t);
        else
            Core.fail(Text.bytes(t.getClass().getSimpleName()), Text.bytes(t.getMessage() == null ? t.toString() : t.getMessage()), t);
    }
}
