package flywheel.runtime;

/** One value of any kind, copied out of (or into) a Vec. */
final class Slot {
    static final int INT = 0, UNSIGNED = 1, REAL = 2, BOOL = 3, REF = 4, CHAR = 5, ENUM = 6;
    /** The kind in the low byte; an enum's id above it. */
    int kind;
    /** An integer, or the bits of a real. */
    long n;
    Object o;

    Slot() {}
    Slot(int kind, long n, Object o) {
        this.kind = kind;
        this.n = n;
        this.o = o;
    }
    static Slot of(Object o) {
        return new Slot(REF, 0, o);
    }
    static Slot of(long n) {
        return new Slot(INT, n, null);
    }
    static Slot of(boolean b) {
        return new Slot(BOOL, b ? 1 : 0, null);
    }
    static Slot of(double d) {
        return new Slot(REAL, Double.doubleToRawLongBits(d), null);
    }
    int base() {
        return kind & 0xff;
    }
    double real() {
        return base() == REAL ? Double.longBitsToDouble(n) : 0;
    }
    /** The string this slot holds, or null. */
    Str string() {
        return o instanceof Str && base() == REF ? (Str) o : null;
    }
}
