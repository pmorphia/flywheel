package flywheel.runtime;

import java.util.Arrays;

/** The references a function's statement owns: released at the statement's end (a sweep). */
public final class Frame {
    private static final Object[] NONE = {};
    private Object[] owned = NONE;
    private int count;

    void add(Object o) {
        if (count == owned.length)
            owned = Arrays.copyOf(owned, count * 2 + 4);
        owned[count++] = o;
    }
    void sweep() {
        while (count > 0) {
            Object o = owned[--count];
            owned[count] = null;
            Core.release(o);
        }
    }
}
