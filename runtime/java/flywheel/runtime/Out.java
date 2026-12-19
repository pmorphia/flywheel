package flywheel.runtime;

import java.io.ByteArrayOutputStream;
import java.io.PrintStream;

/** Buffered standard output. A background thread writes what has waited a moment. */
final class Out {
    private Out() {}
    private static byte[] buffer = new byte[1 << 14];
    private static int count;
    private static boolean flusher;
    private static final ByteArrayOutputStream line = new ByteArrayOutputStream();

    static synchronized void write(String text, boolean newline) {
        if (System.out.getClass() != PrintStream.class) {
            // An application replaced System.out, perhaps to log each line: give it whole lines.
            lines(text, newline);
            return;
        }
        int length = text.length();
        if (count + length + 1 > buffer.length) {
            flush();
            if (length + 1 > buffer.length) {
                byte[] all = Text.raw(text);
                System.out.write(all, 0, all.length);
                length = 0;
                text = "";
            }
        }
        for (int i = 0; i < length; ++i)
            buffer[count + i] = (byte) text.charAt(i);
        count += length;
        if (newline)
            buffer[count++] = '\n';
        if (!flusher) {
            flusher = true;
            Thread t = new Thread(null, Out::background, "flywheel-output", 1 << 18);
            t.setDaemon(true);
            t.start();
        }
    }
    private static void lines(String text, boolean newline) {
        flush();
        int start = 0;
        for (int end; (end = text.indexOf('\n', start)) >= 0; start = end + 1) {
            line.writeBytes(Text.raw(text.substring(start, end)));
            System.out.println(line.toString(java.nio.charset.StandardCharsets.UTF_8));
            line.reset();
        }
        line.writeBytes(Text.raw(text.substring(start)));
        if (newline) {
            System.out.println(line.toString(java.nio.charset.StandardCharsets.UTF_8));
            line.reset();
        }
    }
    private static void background() {
        try {
            for (;;) {
                Thread.sleep(20);
                flush();
            }
        } catch (InterruptedException e) {
            // the application is stopping its threads
        }
    }
    static synchronized void flush() {
        if (count > 0) {
            int n = count;
            count = 0;
            System.out.write(buffer, 0, n);
        }
        System.out.flush();
    }
    static synchronized void error(String text) {
        flush();
        byte[] all = Text.raw(text);
        System.err.write(all, 0, all.length);
        System.err.flush();
    }
}
