package flywheel.runtime;

/** Small operations of generated code that the JVM has no single instruction for. */
public final class Num {
    private Num() {}

    // The result of a comparison instruction (below, at, or above zero) as a bool.
    public static boolean eq(int c) {
        return c == 0;
    }
    public static boolean ne(int c) {
        return c != 0;
    }
    public static boolean lt(int c) {
        return c < 0;
    }
    public static boolean le(int c) {
        return c <= 0;
    }
    public static boolean gt(int c) {
        return c > 0;
    }
    public static boolean ge(int c) {
        return c >= 0;
    }
    public static boolean same(Object a, Object b) {
        return a == b;
    }
    /** Whether either is NaN. */
    public static boolean unordered(double a, double b) {
        return a != a || b != b;
    }

    public static int select(boolean c, int a, int b) {
        return c ? a : b;
    }
    public static long select(boolean c, long a, long b) {
        return c ? a : b;
    }
    public static float select(boolean c, float a, float b) {
        return c ? a : b;
    }
    public static double select(boolean c, double a, double b) {
        return c ? a : b;
    }
    public static Object select(boolean c, Object a, Object b) {
        return c ? a : b;
    }

    // Whether a 64-bit operation overflowed; r is the wrapped result.
    public static boolean adds(long a, long b, long r) {
        return ((a ^ r) & (b ^ r)) < 0;
    }
    public static boolean subs(long a, long b, long r) {
        return ((a ^ b) & (a ^ r)) < 0;
    }
    public static boolean muls(long a, long b, long r) {
        return Math.multiplyHigh(a, b) != r >> 63;
    }
    public static boolean addu(long a, long b, long r) {
        return Long.compareUnsigned(r, a) < 0;
    }
    public static boolean subu(long a, long b, long r) {
        return Long.compareUnsigned(a, b) < 0;
    }
    public static boolean mulu(long a, long b, long r) {
        return Math.multiplyHigh(a, b) + (a >> 63 & b) + (b >> 63 & a) != 0;
    }
    // The same for narrower integers, whose exact result r fits 64 bits.
    public static boolean over(long r, int bits) {
        return r << 64 - bits >> 64 - bits != r;
    }
    public static boolean overu(long r, int bits) {
        return r >>> bits != 0;
    }
    public static long maxu(long a, long b) {
        return Long.compareUnsigned(a, b) > 0 ? a : b;
    }
    public static long minu(long a, long b) {
        return Long.compareUnsigned(a, b) < 0 ? a : b;
    }

    // Numbers passed to Java parameters narrower than Flywheel's.
    public static int toInt(long n) {
        return Math.toIntExact(n);
    }
    public static int toShort(long n) {
        if (n != (short) n)
            throw new ArithmeticException("integer overflow");
        return (int) n;
    }
    public static int toByte(long n) {
        if (n != (byte) n)
            throw new ArithmeticException("integer overflow");
        return (int) n;
    }
    public static int toChar(long n) {
        if (n != (char) n)
            throw new ArithmeticException("the character does not fit a Java char");
        return (int) n;
    }
}
