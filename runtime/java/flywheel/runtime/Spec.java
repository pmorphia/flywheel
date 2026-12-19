package flywheel.runtime;

import java.math.BigDecimal;
import java.math.RoundingMode;

/** A format spec, as in {price:.2f}: [[fill]align][sign][#][0][width][,|_][.precision][type]. */
public final class Spec {
    private String fill = " ";
    private char align, sign = '-', type, grouping;
    private boolean alternate, zero;
    private int width = -1, precision = -1;
    private final String text;
    private int i;

    private static boolean isAlign(char c) {
        return c == '<' || c == '>' || c == '^' || c == '=';
    }
    private Spec(String text) {
        this.text = text;
        // The fill is any one character (possibly of several bytes) followed by an alignment.
        int first = text.isEmpty() ? 0 : Text.width(text.charAt(0));
        if (first > 0 && first < text.length() && isAlign(text.charAt(first))) {
            fill = text.substring(0, first);
            align = text.charAt(first);
            i = first + 1;
        } else if (!text.isEmpty() && isAlign(text.charAt(0)))
            align = text.charAt(i++);
        if (next("+- "))
            sign = text.charAt(i++);
        if (next("#")) {
            alternate = true;
            ++i;
        }
        if (next("0")) {
            zero = true;
            ++i;
        }
        width = number();
        if (next(",_"))
            grouping = text.charAt(i++);
        if (next(".")) {
            ++i;
            precision = number();
            if (precision < 0)
                throw error("format spec '" + text + "' needs digits after '.'");
        }
        if (i < text.length())
            type = text.charAt(i++);
        if (i != text.length())
            throw error("invalid format spec '" + text + "'");
    }
    private static Fail error(String message) {
        return new Fail(message, "ValueError");
    }
    private boolean next(String any) {
        return i < text.length() && any.indexOf(text.charAt(i)) >= 0;
    }
    private int number() {
        int n = -1;
        while (i < text.length() && Text.digit(text.charAt(i))) {
            n = (n < 0 ? 0 : n) * 10 + text.charAt(i++) - '0';
            if (n > 1000000)
                throw error("format width or precision is too large");
        }
        return n;
    }
    /** Inserts a separator between groups of `size` digits of the integer part. */
    private static String group(String digits, char separator, int size, boolean all) {
        if (separator == 0)
            return digits;
        int end = 0;
        while (end < digits.length() && (all || Text.digit(digits.charAt(end))))
            ++end;
        StringBuilder out = new StringBuilder();
        for (int i = 0; i < end; ++i) {
            if (i > 0 && (end - i) % size == 0)
                out.append(separator);
            out.append(digits.charAt(i));
        }
        return out.append(digits, end, digits.length()).toString();
    }
    private String pad(String prefix, String body, char usual) {
        int missing = width - Text.length(prefix) - Text.length(body);
        if (missing <= 0)
            return prefix + body;
        String with = align != 0 ? fill : zero ? "0" : " ";
        switch (align != 0 ? align : zero ? '=' : usual) {
        case '<':
            return prefix + body + with.repeat(missing);
        case '^':
            return with.repeat(missing / 2) + prefix + body + with.repeat(missing - missing / 2);
        case '=':
            return prefix + with.repeat(missing) + body;
        default:
            return with.repeat(missing) + prefix + body;
        }
    }
    private String sign(boolean negative) {
        return negative ? "-" : sign == '+' ? "+" : sign == ' ' ? " " : "";
    }
    private boolean real() {
        return type != 0 && "fFeEgG%".indexOf(type) >= 0;
    }
    private String integer(long value, boolean unsigned) {
        char type = this.type == 0 ? 'd' : this.type;
        if (precision >= 0)
            throw error("precision is not allowed for integer format '" + text + "'");
        boolean negative = !unsigned && value < 0;
        long magnitude = negative ? -value : value;
        if (type == 'c') {
            if (negative || magnitude < 0 || magnitude > 0x10ffff)
                throw error("character code out of range");
            return pad("", Text.of((int) magnitude), '<');
        }
        int base = type == 'x' || type == 'X' ? 16 : type == 'o' ? 8 : type == 'b' ? 2 : 10;
        if (base == 10 && type != 'd' && type != 'n')
            throw error("unknown integer format type '" + type + "'");
        String digits = Long.toUnsignedString(magnitude, base);
        if (type == 'X')
            digits = digits.toUpperCase(java.util.Locale.ROOT);
        if (grouping == ',' && base != 10)
            throw error("',' grouping applies to decimal numbers");
        digits = group(digits, grouping, base == 10 ? 3 : 4, true);
        String prefix = sign(negative);
        if (alternate && base != 10)
            prefix += base == 16 ? (type == 'X' ? "0X" : "0x") : base == 8 ? "0o" : "0b";
        return pad(prefix, digits, '>');
    }
    /** The shortest text that reads back as `d`, as std::to_chars writes it, with a point. */
    static String shortest(double d) {
        if (d == 0)
            return "0.0";
        BigDecimal best = new BigDecimal(Double.toString(d)).stripTrailingZeros();
        for (int p = 15; p < 17 && best.precision() > p; ++p) {
            BigDecimal shorter = new BigDecimal(d).round(new java.math.MathContext(p, RoundingMode.HALF_EVEN));
            if (shorter.doubleValue() == d)
                best = shorter.stripTrailingZeros();
        }
        String digits = best.unscaledValue().toString();
        int n = digits.length(), exponent = n - 1 - best.scale();
        int scientific = n + (n > 1 ? 1 : 0) + (Math.abs(exponent) >= 100 ? 5 : 4);
        int fixed = exponent < 0 ? n + 1 - exponent : Math.max(n > exponent + 1 ? n + 1 : 0, exponent + 1);
        if (fixed > scientific) {
            String e = Integer.toString(Math.abs(exponent));
            return digits.charAt(0) + (n > 1 ? "." + digits.substring(1) : "") + (exponent < 0 ? "e-" : "e+") +
                (e.length() < 2 ? "0" + e : e);
        }
        String plain = best.toPlainString();
        return plain.indexOf('.') < 0 ? plain + ".0" : plain;
    }
    private static String fixed(double d, int precision) {
        return new BigDecimal(d).setScale(precision, RoundingMode.HALF_EVEN).toPlainString();
    }
    private static String scientific(double d, int precision) {
        BigDecimal b = new BigDecimal(d);
        int exponent = 0;
        String digits = "0".repeat(precision + 1);
        if (d != 0) {
            b = b.round(new java.math.MathContext(precision + 1, RoundingMode.HALF_EVEN));
            digits = b.unscaledValue().toString();
            exponent = digits.length() - 1 - b.scale();
            digits = digits.length() > precision + 1 ? digits.substring(0, precision + 1)
                : digits + "0".repeat(precision + 1 - digits.length());
        }
        String e = Integer.toString(Math.abs(exponent));
        return digits.charAt(0) + (precision > 0 ? "." + digits.substring(1) : "") + (exponent < 0 ? "e-" : "e+") +
            (e.length() < 2 ? "0" + e : e);
    }
    private String real(double value) {
        if (type != 0 && !real() && type != 'n')
            throw error("unknown number format type '" + type + "'");
        boolean nan = value != value, negative = !nan && 1 / value != Double.POSITIVE_INFINITY && (value < 0 || value == 0);
        if (Double.isInfinite(value))
            negative = value < 0;
        double magnitude = Math.abs(value);
        int places = precision < 0 ? 6 : precision;
        String body;
        if (nan || Double.isInfinite(value))
            body = nan ? "nan" : "inf";
        else if (type == 0)
            body = precision >= 0 ? Text.real(magnitude, Math.max(precision, 1)) : shortest(magnitude);
        else if (type == '%')
            body = fixed(magnitude * 100, places) + "%";
        else if (type == 'f' || type == 'F')
            body = fixed(magnitude, places);
        else if (type == 'e' || type == 'E')
            body = scientific(magnitude, places);
        else
            body = Text.real(magnitude, Math.max(places, 1));
        if (type == 'E' || type == 'G')
            body = body.toUpperCase(java.util.Locale.ROOT);
        return pad(sign(negative), group(body, grouping, 3, false), '>');
    }
    public static Obj fw_format_int(Frame f, long value, long unsigned, Object spec) throws Fail {
        Spec s = new Spec(Core.text(spec));
        return Core.string(f, s.real() ? s.real(unsigned != 0 ? Strings.unsigned(value) : value)
                                       : s.integer(value, unsigned != 0));
    }
    public static Obj fw_format_real(Frame f, double value, Object spec) throws Fail {
        Spec s = new Spec(Core.text(spec));
        if (s.type != 0 && "dxXobc".indexOf(s.type) >= 0) {
            if (value != Math.rint(value) || Double.isInfinite(value))
                throw error("format type '" + s.type + "' needs a whole number");
            return Core.string(f, s.integer((long) value, false));
        }
        return Core.string(f, s.real(value));
    }
    public static Obj fw_format_text(Frame f, Object value, Object spec) throws Fail {
        Spec s = new Spec(Core.text(spec));
        if (s.type != 0 && s.type != 's')
            throw error("format type '" + s.type + "' needs a number");
        if (s.sign != '-' || s.grouping != 0 || s.alternate)
            throw error("sign, grouping, and '#' apply to numbers");
        String body = Core.text(value);
        if (s.precision >= 0) {
            int at = 0;
            for (int n = 0; at < body.length() && n < s.precision; ++n)
                at += Text.width(body.charAt(at));
            body = body.substring(0, Math.min(at, body.length()));
        }
        return Core.string(f, s.pad("", body, '<'));
    }
}
