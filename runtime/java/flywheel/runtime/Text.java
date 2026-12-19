package flywheel.runtime;

import java.math.BigDecimal;
import java.math.MathContext;
import java.math.RoundingMode;
import java.nio.charset.StandardCharsets;

/**
 * Byte strings. A Flywheel string is a sequence of UTF-8 bytes; the runtime keeps it in a Java
 * String with one char (0-255) per byte, which the JVM stores compactly and compares quickly.
 */
final class Text {
    private Text() {}
    static final String HEX = "0123456789abcdef";

    static String of(byte[] bytes) {
        return new String(bytes, StandardCharsets.ISO_8859_1);
    }
    static String of(byte[] bytes, int from, int length) {
        return new String(bytes, from, length, StandardCharsets.ISO_8859_1);
    }
    static byte[] raw(String text) {
        return text.getBytes(StandardCharsets.ISO_8859_1);
    }
    static boolean ascii(String s) {
        for (int i = 0; i < s.length(); ++i)
            if (s.charAt(i) >= 0x80)
                return false;
        return true;
    }
    /** An ordinary Java string from a byte string. */
    static String unicode(String text) {
        return ascii(text) ? text : new String(raw(text), StandardCharsets.UTF_8);
    }
    /** A byte string from an ordinary Java string. */
    static String bytes(String java) {
        return ascii(java) ? java : of(java.getBytes(StandardCharsets.UTF_8));
    }
    static int hexDigit(char c) {
        return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10
            : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
    }
    /** Unicode scalar values in a byte string. */
    static int length(String s) {
        int n = 0;
        for (int i = 0, e = s.length(); i < e; ++i)
            if ((s.charAt(i) & 0xc0) != 0x80)
                ++n;
        return n;
    }
    static int width(char lead) {
        return lead < 0x80 ? 1 : lead < 0xe0 ? 2 : lead < 0xf0 ? 3 : 4;
    }
    static int scalar(String s, int at) {
        char c = s.charAt(at);
        int n = width(c);
        int v = n == 1 ? c : c & (0x3f >> (n - 1));
        for (int k = 1; k < n && at + k < s.length(); ++k)
            v = (v << 6) | (s.charAt(at + k) & 63);
        return v;
    }
    static int[] decode(String s) {
        int[] out = new int[s.length()];
        int n = 0;
        for (int i = 0; i < s.length(); i += width(s.charAt(i)))
            out[n++] = scalar(s, i);
        return n == out.length ? out : java.util.Arrays.copyOf(out, n);
    }
    static void append(StringBuilder out, int v) {
        if (v < 0x80)
            out.append((char) v);
        else if (v < 0x800)
            out.append((char) (0xc0 | (v >> 6))).append((char) (0x80 | (v & 63)));
        else if (v < 0x10000)
            out.append((char) (0xe0 | (v >> 12))).append((char) (0x80 | ((v >> 6) & 63)))
                .append((char) (0x80 | (v & 63)));
        else
            out.append((char) (0xf0 | (v >> 18))).append((char) (0x80 | ((v >> 12) & 63)))
                .append((char) (0x80 | ((v >> 6) & 63))).append((char) (0x80 | (v & 63)));
    }
    static String encode(int[] chars, int from, int to) {
        StringBuilder out = new StringBuilder(to - from);
        for (int i = from; i < to; ++i)
            append(out, chars[i]);
        return out.toString();
    }
    static String of(int scalar) {
        if (scalar < 0x80)
            return String.valueOf((char) scalar);
        StringBuilder out = new StringBuilder(4);
        append(out, scalar);
        return out.toString();
    }
    static boolean validScalar(long v) {
        return v >= 0 && v <= 0x10ffff && !(v >= 0xd800 && v <= 0xdfff);
    }
    static boolean digit(char c) {
        return c >= '0' && c <= '9';
    }
    /** A type as written in source: module prefixes ($m0$) are dropped. */
    static String shownType(String type) {
        if (type.indexOf("$m") < 0)
            return type;
        StringBuilder out = new StringBuilder();
        for (int i = 0; i < type.length();) {
            if (type.startsWith("$m", i)) {
                int p = i + 2;
                while (p < type.length() && digit(type.charAt(p)))
                    ++p;
                if (p > i + 2 && p < type.length() && type.charAt(p) == '$') {
                    i = p + 1;
                    continue;
                }
            }
            out.append(type.charAt(i++));
        }
        return out.toString();
    }

    static String sourceType(String type) {
        return shownType(type.replace("$native$", ""));
    }

    /** %.15g: up to 15 significant digits, without trailing zeros. */
    static String real(double d) {
        return real(d, 15);
    }
    static String real(double d, int precision) {
        if (d != d)
            return "nan";
        if (Double.isInfinite(d))
            return d > 0 ? "inf" : "-inf";
        if (d == 0)
            return 1 / d < 0 ? "-0" : "0";
        if (precision == 15 && d == (long) d && Math.abs(d) < 1e15)
            return Long.toString((long) d);
        BigDecimal exact = null;
        if (precision == 15) {
            // The shortest text that reads back as `d` is also its rounding to 15 digits, when it
            // has no more than that.
            String shortest = Double.toString(d);
            int digits = 0;
            for (int i = 0; i < shortest.length() && shortest.charAt(i) != 'E'; ++i)
                if (digit(shortest.charAt(i)))
                    ++digits;
            if (digits <= 15)
                exact = new BigDecimal(shortest);
        }
        if (exact == null)
            exact = new BigDecimal(d).round(new MathContext(precision, RoundingMode.HALF_EVEN));
        exact = exact.stripTrailingZeros();
        String digits = exact.unscaledValue().abs().toString();
        int exponent = digits.length() - 1 - exact.scale();
        StringBuilder out = new StringBuilder(24);
        if (d < 0)
            out.append('-');
        if (exponent < -4 || exponent >= precision) {
            out.append(digits.charAt(0));
            if (digits.length() > 1)
                out.append('.').append(digits, 1, digits.length());
            out.append('e').append(exponent < 0 ? '-' : '+');
            int e = Math.abs(exponent);
            if (e < 10)
                out.append('0');
            out.append(e);
        } else if (exponent < 0) {
            out.append("0.");
            for (int i = -1; i > exponent; --i)
                out.append('0');
            out.append(digits);
        } else if (digits.length() <= exponent + 1) {
            out.append(digits);
            for (int i = digits.length(); i <= exponent; ++i)
                out.append('0');
        } else
            out.append(digits, 0, exponent + 1).append('.').append(digits, exponent + 1, digits.length());
        return out.toString();
    }

    // Numbers from text, accepting exactly what std::from_chars does on all of `s`.
    static Long parseInt(String s) {
        int i = s.startsWith("-") ? 1 : 0;
        if (i == s.length())
            return null;
        for (int k = i; k < s.length(); ++k)
            if (!digit(s.charAt(k)))
                return null;
        try {
            return Long.parseLong(s);
        } catch (NumberFormatException e) {
            return null;
        }
    }
    static Long parseUnsigned(String s) {
        if (s.isEmpty())
            return null;
        for (int k = 0; k < s.length(); ++k)
            if (!digit(s.charAt(k)))
                return null;
        try {
            return Long.parseUnsignedLong(s);
        } catch (NumberFormatException e) {
            return null;
        }
    }
    /** Null unless `s` is a finite decimal number in range. */
    static Double parseReal(String s) {
        int i = s.startsWith("-") ? 1 : 0, digits = 0;
        boolean zero = true;
        for (; i < s.length() && digit(s.charAt(i)); ++i, ++digits)
            zero &= s.charAt(i) == '0';
        if (i < s.length() && s.charAt(i) == '.')
            for (++i; i < s.length() && digit(s.charAt(i)); ++i, ++digits)
                zero &= s.charAt(i) == '0';
        if (digits == 0)
            return null;
        if (i < s.length() && (s.charAt(i) == 'e' || s.charAt(i) == 'E')) {
            ++i;
            if (i < s.length() && (s.charAt(i) == '+' || s.charAt(i) == '-'))
                ++i;
            int start = i;
            while (i < s.length() && digit(s.charAt(i)))
                ++i;
            if (start == i)
                return null;
        }
        if (i != s.length())
            return null;
        double d = Double.parseDouble(s);
        return Double.isInfinite(d) || (d == 0 && !zero) ? null : d;
    }
}
