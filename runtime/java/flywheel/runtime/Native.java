package flywheel.runtime;

import java.io.IOException;
import java.io.InputStream;
import java.io.UncheckedIOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;

/** `flywheel --jar --native`: runs the native library that the jar carries. */
public final class Native {
    private Native() {}

    /** The program's main function; the library registers it when it is loaded. */
    private static native int run(byte[][] arguments);

    public static void main(Class<?> program, String[] arguments) {
        load();
        byte[][] all = new byte[arguments.length + 1][];
        all[0] = place().getBytes(StandardCharsets.UTF_8);
        for (int i = 0; i < arguments.length; i++)
            all[i + 1] = arguments[i].getBytes(StandardCharsets.UTF_8);
        int[] status = {1};
        Thread t = new Thread(null, () -> {
            Thread.currentThread().setContextClassLoader(program.getClassLoader());
            status[0] = run(all);
        }, "main", 512L << 20);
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
        if (status[0] != 0)
            System.exit(status[0]);
    }
    /** Where the jar is. */
    private static String place() {
        try {
            return Path.of(Native.class.getProtectionDomain().getCodeSource().getLocation().toURI()).toString();
        } catch (Exception e) {
            return "";
        }
    }
    private static void load() {
        boolean windows = System.getProperty("os.name").startsWith("Windows");
        try (InputStream in = Native.class.getResourceAsStream("program")) {
            if (in == null)
                throw new IllegalStateException("the jar has lost its native library");
            Path file = Files.createTempFile("flywheel", windows ? ".dll" : ".so");
            try {
                Files.copy(in, file, StandardCopyOption.REPLACE_EXISTING);
                System.load(file.toAbsolutePath().toString());
            } finally {
                // Windows keeps a loaded library's file until the program ends.
                if (windows)
                    file.toFile().deleteOnExit();
                else
                    Files.delete(file);
            }
        } catch (IOException e) {
            throw new UncheckedIOException(e);
        } catch (UnsatisfiedLinkError e) {
            System.err.println("This jar holds native code for another operating system or processor (" + e.getMessage() + ")");
            System.exit(1);
        }
    }
}
