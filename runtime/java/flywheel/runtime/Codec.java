package flywheel.runtime;

import java.io.ByteArrayOutputStream;
import java.security.GeneralSecurityException;
import java.security.MessageDigest;
import java.security.SecureRandom;
import java.util.ArrayList;
import java.util.List;
import java.util.zip.Adler32;
import java.util.zip.CRC32;
import java.util.zip.DataFormatException;
import java.util.zip.Deflater;
import java.util.zip.Inflater;

/** Hashes, encodings, secure random numbers, UUIDs, byte access, and compression. */
public final class Codec {
    private Codec() {}

    private static Fail error(String message) {
        return new Fail(message, "ValueError");
    }
    private static byte[] digest(String algorithm, byte[]... parts) {
        try {
            MessageDigest d = MessageDigest.getInstance(algorithm);
            for (byte[] p : parts)
                d.update(p);
            return d.digest();
        } catch (GeneralSecurityException e) {
            throw new Fail(algorithm + " is unavailable in this JVM");
        }
    }
    static String hex(byte[] bytes) {
        StringBuilder out = new StringBuilder(bytes.length * 2);
        for (byte b : bytes)
            out.append(Text.HEX.charAt(b >> 4 & 15)).append(Text.HEX.charAt(b & 15));
        return out.toString();
    }
    static byte[] sha1(String text) {
        return digest("SHA-1", Text.raw(text));
    }
    /** 0 sha256, 1 sha1, 2 md5; hex unless raw; an HMAC when key is not null. */
    public static Obj fw_hash(Frame f, Object text, long algorithm, long raw, Object key) throws Fail {
        String name = algorithm == 0 ? "SHA-256" : algorithm == 1 ? "SHA-1" : "MD5";
        byte[] data = Text.raw(Core.text(text)), out;
        if (key == null)
            out = digest(name, data);
        else {
            byte[] k = Text.raw(Core.text(key));
            if (k.length > 64)
                k = digest(name, k);
            byte[] inner = new byte[64], outer = new byte[64];
            for (int i = 0; i < 64; ++i) {
                byte b = i < k.length ? k[i] : 0;
                inner[i] = (byte) (b ^ 0x36);
                outer[i] = (byte) (b ^ 0x5c);
            }
            out = digest(name, outer, digest(name, inner, data));
        }
        return Core.string(f, raw != 0 ? Text.of(out) : hex(out));
    }

    // Encodings -----------------------------------------------------------------------------------
    static String base64(byte[] data, boolean url) {
        return Text.of(url ? java.util.Base64.getUrlEncoder().withoutPadding().encode(data)
                           : java.util.Base64.getEncoder().encode(data));
    }
    private static String unbase64(String text) {
        StringBuilder out = new StringBuilder();
        int buffer = 0, bits = 0;
        boolean padded = false;
        for (int i = 0; i < text.length(); ++i) {
            char c = text.charAt(i);
            int v;
            if (c >= 'A' && c <= 'Z')
                v = c - 'A';
            else if (c >= 'a' && c <= 'z')
                v = c - 'a' + 26;
            else if (Text.digit(c))
                v = c - '0' + 52;
            else if (c == '+' || c == '-')
                v = 62;
            else if (c == '/' || c == '_')
                v = 63;
            else if (c == '=') {
                padded = true;
                continue;
            } else if (c == '\n' || c == '\r' || c == ' ' || c == '\t')
                continue;
            else
                throw error("invalid base64 character '" + c + "'");
            if (padded)
                throw error("base64 data continues after '='");
            buffer = buffer << 6 | v;
            bits += 6;
            if (bits >= 8) {
                bits -= 8;
                out.append((char) (buffer >> bits & 0xff));
            }
        }
        if (bits >= 6)
            throw error("truncated base64 data");
        return out.toString();
    }
    private static String unhex(String text) {
        if (text.length() % 2 != 0)
            throw error("hex text must have an even number of digits");
        StringBuilder out = new StringBuilder();
        for (int i = 0; i < text.length(); i += 2) {
            int hi = Text.hexDigit(text.charAt(i)), lo = Text.hexDigit(text.charAt(i + 1));
            if (hi < 0 || lo < 0)
                throw error("invalid hex digit in '" + text.substring(i, i + 2) + "'");
            out.append((char) (hi * 16 + lo));
        }
        return out.toString();
    }
    static String percent(String text, boolean form) {
        StringBuilder out = new StringBuilder();
        for (int i = 0; i < text.length(); ++i) {
            char c = text.charAt(i);
            if (Text.digit(c) || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || "-_.~".indexOf(c) >= 0)
                out.append(c);
            else if (form && c == ' ')
                out.append('+');
            else
                out.append('%').append("0123456789ABCDEF".charAt(c >> 4)).append("0123456789ABCDEF".charAt(c & 15));
        }
        return out.toString();
    }
    private static String unpercent(String text, boolean form) {
        StringBuilder out = new StringBuilder();
        for (int i = 0; i < text.length(); ++i) {
            char c = text.charAt(i);
            if (c != '%') {
                out.append(form && c == '+' ? ' ' : c);
                continue;
            }
            int hi = i + 2 < text.length() ? Text.hexDigit(text.charAt(i + 1)) : -1;
            int lo = hi < 0 ? -1 : Text.hexDigit(text.charAt(i + 2));
            if (lo < 0)
                throw error("invalid percent escape in '" + text + "'");
            out.append((char) (hi * 16 + lo));
            i += 2;
        }
        return out.toString();
    }
    /** 0 base64, 1 base64url (unpadded), 2 hex, 3 percent (URL component), 4 form (+ for space). */
    public static Obj fw_encode(Frame f, Object text, long format, long decode) throws Fail {
        String data = Core.text(text);
        if (format <= 1)
            return Core.string(f, decode != 0 ? unbase64(data) : base64(Text.raw(data), format == 1));
        if (format == 2)
            return Core.string(f, decode != 0 ? unhex(data) : hex(Text.raw(data)));
        return Core.string(f, decode != 0 ? unpercent(data, format == 4) : percent(data, format == 4));
    }

    // Bytes ---------------------------------------------------------------------------------------
    public static Obj fw_bytes_xor(Frame f, Object data, Object key) throws Fail {
        String d = Core.text(data), k = Core.text(key);
        if (k.isEmpty())
            throw error("encoding.xor needs a non-empty key");
        StringBuilder out = new StringBuilder(d.length());
        for (int i = 0; i < d.length(); ++i)
            out.append((char) (d.charAt(i) ^ k.charAt(i % k.length())));
        return Core.string(f, out);
    }
    public static long fw_byte_length(Object text) throws Fail {
        return Core.text(text).length();
    }
    public static long fw_byte_at(Object text, long index) throws Fail {
        String t = Core.text(text);
        long i = index < 0 ? index + t.length() : index;
        if (i < 0 || i >= t.length())
            throw new Fail("byte index " + index + " out of range", "IndexError");
        return t.charAt((int) i);
    }
    public static Obj fw_byte_slice(Frame f, Object text, long start, long end) throws Fail {
        String t = Core.text(text);
        long size = t.length();
        long a = Math.max(0, Math.min(size, start < 0 ? start + size : start));
        long b = end == Long.MIN_VALUE ? size : Math.max(0, Math.min(size, end < 0 ? end + size : end));
        return Core.string(f, b > a ? t.substring((int) a, (int) b) : "");
    }
    public static Obj fw_byte_string(Frame f, long value) throws Fail {
        if (value < 0 || value > 255)
            throw error("a byte is 0 to 255, got " + value);
        return Core.string(f, String.valueOf((char) value));
    }
    /** Constant-time comparison for secrets such as tokens and MACs. */
    public static long fw_secure_equal(Object a, Object b) throws Fail {
        return MessageDigest.isEqual(Text.raw(Core.text(a)), Text.raw(Core.text(b))) ? 1 : 0;
    }

    // Secure random numbers -----------------------------------------------------------------------
    static final SecureRandom random = new SecureRandom();

    static byte[] secure(int count) {
        byte[] out = new byte[count];
        random.nextBytes(out);
        return out;
    }
    public static Obj fw_random_bytes(Frame f, long count, long hex) throws Fail {
        if (count < 0 || count > 1 << 26)
            throw error("byte count must be in 0..67108864");
        byte[] bytes = secure((int) count);
        return Core.string(f, hex != 0 ? hex(bytes) : Text.of(bytes));
    }
    public static long fw_secure_int(long low, long high) throws Fail {
        if (low > high)
            throw error("random_int requires low <= high");
        long bound = high - low + 1;
        if (bound == 0)
            return random.nextLong();
        // Rejection sampling avoids modulo bias.
        long limit = -1 - Long.remainderUnsigned(-1, bound);
        for (;;) {
            long v = random.nextLong();
            if (Long.compareUnsigned(v, limit) < 0)
                return low + Long.remainderUnsigned(v, bound);
        }
    }
    /** Version 4 (random) or 7 (Unix time in milliseconds, then random). */
    public static Obj fw_uuid(Frame f, long version) throws Fail {
        byte[] b = secure(16);
        if (version == 7) {
            long ms = System.currentTimeMillis();
            for (int i = 0; i < 6; ++i)
                b[i] = (byte) (ms >> 8 * (5 - i));
        }
        b[6] = (byte) (b[6] & 0x0f | version << 4);
        b[8] = (byte) (b[8] & 0x3f | 0x80);
        String h = hex(b);
        return Core.string(f, h.substring(0, 8) + "-" + h.substring(8, 12) + "-" + h.substring(12, 16) + "-" +
                              h.substring(16, 20) + "-" + h.substring(20));
    }
    public static long fw_uuid_valid(Object text) throws Fail {
        String s = Core.text(text);
        if (s.length() != 36)
            return 0;
        for (int i = 0; i < 36; ++i)
            if (i == 8 || i == 13 || i == 18 || i == 23 ? s.charAt(i) != '-' : Text.hexDigit(s.charAt(i)) < 0)
                return 0;
        return 1;
    }

    // Compression ---------------------------------------------------------------------------------
    static long crc(byte[] data) {
        CRC32 c = new CRC32();
        c.update(data);
        return c.getValue();
    }
    static byte[] deflate(byte[] data, int level) {
        Deflater d = new Deflater(level, true);
        try {
            d.setInput(data);
            d.finish();
            var out = new ByteArrayOutputStream(data.length / 2 + 64);
            byte[] buffer = new byte[16384];
            while (!d.finished())
                out.write(buffer, 0, d.deflate(buffer));
            return out.toByteArray();
        } finally {
            d.end();
        }
    }
    /** Inflates from `start`; end[0] becomes where the compressed data ended. */
    static byte[] inflate(byte[] data, int start, int[] end) {
        Inflater n = new Inflater(true);
        try {
            start = Math.min(start, data.length);
            n.setInput(data, start, data.length - start);
            var out = new ByteArrayOutputStream(data.length * 2 + 64);
            byte[] buffer = new byte[16384];
            while (!n.finished()) {
                int count = n.inflate(buffer);
                if (count == 0 && !n.finished())
                    throw error("compressed data is truncated");
                out.write(buffer, 0, count);
            }
            if (end != null)
                end[0] = start + (int) n.getBytesRead();
            return out.toByteArray();
        } catch (DataFormatException e) {
            throw error("invalid compressed data");
        } finally {
            n.end();
        }
    }
    private static void little(ByteArrayOutputStream out, long v, int bytes) {
        for (int i = 0; i < bytes; ++i)
            out.write((int) (v >> 8 * i));
    }
    private static long little(byte[] in, long at, int bytes) {
        if (at < 0 || at + bytes > in.length)
            throw error("compressed data is truncated");
        long v = 0;
        for (int i = 0; i < bytes; ++i)
            v |= (in[(int) at + i] & 0xffL) << 8 * i;
        return v;
    }
    static byte[] gzip(byte[] data, int level) {
        var out = new ByteArrayOutputStream();
        out.writeBytes(new byte[] {0x1f, (byte) 0x8b, 8, 0, 0, 0, 0, 0, 0, (byte) 0xff});
        out.writeBytes(deflate(data, level));
        little(out, crc(data), 4);
        little(out, data.length, 4);
        return out.toByteArray();
    }
    static byte[] gunzip(byte[] d) {
        var out = new ByteArrayOutputStream();
        // Concatenated gzip members decompress to the concatenation of their data.
        for (int at = 0; at < d.length;) {
            if (d.length - at < 18 || d[at] != 0x1f || d[at + 1] != (byte) 0x8b || d[at + 2] != 8)
                throw error("not gzip data");
            int flags = d[at + 3], p = at + 10;
            if ((flags & 4) != 0)
                p += 2 + (int) little(d, p, 2);
            for (int flag = 8; flag <= 16; flag *= 2)
                if ((flags & flag) != 0) {
                    while (p < d.length && d[p] != 0)
                        ++p;
                    ++p;
                }
            if ((flags & 2) != 0)
                p += 2;
            int[] end = {0};
            byte[] member = inflate(d, p, end);
            if (little(d, end[0], 4) != crc(member))
                throw error("gzip checksum mismatch");
            out.writeBytes(member);
            at = end[0] + 8;
        }
        return out.toByteArray();
    }
    private static long adler(byte[] data) {
        Adler32 a = new Adler32();
        a.update(data);
        return a.getValue();
    }
    static byte[] zlib(byte[] data, int level) {
        var out = new ByteArrayOutputStream();
        out.write(0x78);
        out.write(0x9c);
        out.writeBytes(deflate(data, level));
        long a = adler(data);
        for (int i = 24; i >= 0; i -= 8)
            out.write((int) (a >> i));
        return out.toByteArray();
    }
    static byte[] unzlib(byte[] d) {
        if (d.length < 6 || (d[0] & 15) != 8 || ((d[0] & 0xff) << 8 | d[1] & 0xff) % 31 != 0)
            throw error("not zlib data");
        int[] end = {0};
        byte[] out = inflate(d, 2, end);
        if (end[0] + 4 > d.length)
            throw error("zlib data is truncated");
        long stored = 0;
        for (int i = 0; i < 4; ++i)
            stored = stored << 8 | d[end[0] + i] & 0xff;
        if (stored != adler(out))
            throw error("zlib checksum mismatch");
        return out;
    }
    /** 0 gzip, 1 zlib, 2 raw deflate. */
    public static Obj fw_compress(Frame f, Object text, long format, long level) throws Fail {
        if (level < 0 || level > 9)
            throw error("compression level must be in 0..9");
        byte[] d = Text.raw(Core.text(text));
        int l = (int) level;
        return Core.string(f, Text.of(format == 0 ? gzip(d, l) : format == 1 ? zlib(d, l) : deflate(d, l)));
    }
    public static Obj fw_decompress(Frame f, Object text, long format) throws Fail {
        byte[] d = Text.raw(Core.text(text));
        return Core.string(f, Text.of(format == 0 ? gunzip(d) : format == 1 ? unzlib(d) : inflate(d, 0, null)));
    }
    public static long fw_crc32(Object text) throws Fail {
        return crc(Text.raw(Core.text(text)));
    }
    private static void entry(ByteArrayOutputStream to, boolean central, byte[] name, boolean store, long crc,
                              int packed, int size, int offset) {
        little(to, central ? 0x02014b50 : 0x04034b50, 4);
        if (central)
            little(to, 20, 2);    // made by
        little(to, 20, 2);        // version needed
        little(to, 0x0800, 2);    // UTF-8 names
        little(to, store ? 0 : 8, 2);
        little(to, 0, 4);         // time and date
        little(to, crc, 4);
        little(to, packed, 4);
        little(to, size, 4);
        little(to, name.length, 2);
        little(to, 0, 2);
        if (central) {
            little(to, 0, 6);     // comment, disk, internal attributes
            little(to, 0, 4);     // external attributes
            little(to, offset, 4);
        }
        to.writeBytes(name);
    }
    public static Obj fw_zip(Frame f, Object files) throws Fail {
        Table t = Table.of(files);
        List<String> names;
        Slot[] contents;
        synchronized (t) {
            names = Data.names(t);
            contents = Core.items(t);
        }
        var out = new ByteArrayOutputStream();
        var directory = new ByteArrayOutputStream();
        for (int i = 0; i < contents.length; ++i) {
            byte[] name = Text.raw(names.get(i)), data = Text.raw(Core.text(contents[i].o)), packed = deflate(data, 6);
            boolean store = packed.length >= data.length;
            byte[] body = store ? data : packed;
            int offset = out.size();
            entry(out, false, name, store, crc(data), body.length, data.length, offset);
            out.writeBytes(body);
            entry(directory, true, name, store, crc(data), body.length, data.length, offset);
        }
        int start = out.size();
        out.writeBytes(directory.toByteArray());
        little(out, 0x06054b50, 4);
        little(out, 0, 4);
        little(out, contents.length, 2);
        little(out, contents.length, 2);
        little(out, directory.size(), 4);
        little(out, start, 4);
        little(out, 0, 2);
        return Core.string(f, Text.of(out.toByteArray()));
    }
    public static Obj fw_unzip(Frame f, Object data) throws Fail {
        byte[] d = Text.raw(Core.text(data));
        int end = d.length - 22;
        while (end >= 0 && d.length - end <= 65557 && little(d, end, 4) != 0x06054b50)
            --end;
        if (end < 0 || d.length - end > 65557)
            throw error("not a zip archive");
        long count = little(d, end + 10, 2), p = little(d, end + 16, 4);
        Table out = Table.strings(f);
        for (long n = 0; n < count; ++n) {
            if (little(d, p, 4) != 0x02014b50)
                throw error("corrupt zip central directory");
            long method = little(d, p + 10, 2), crc = little(d, p + 16, 4), size = little(d, p + 20, 4);
            int length = (int) little(d, p + 28, 2);
            long extra = little(d, p + 30, 2) + little(d, p + 32, 2), local = little(d, p + 42, 4);
            if (p + 46 + length > d.length)
                throw error("corrupt zip central directory");
            String name = Text.of(d, (int) p + 46, length);
            p += 46 + length + extra;
            if (little(d, local, 4) != 0x04034b50)
                throw error("corrupt zip entry '" + name + "'");
            long body = local + 30 + little(d, local + 26, 2) + little(d, local + 28, 2);
            if (body + size > d.length)
                throw error("zip entry '" + name + "' is truncated");
            byte[] packed = java.util.Arrays.copyOfRange(d, (int) body, (int) (body + size)), content;
            if (method == 0)
                content = packed;
            else if (method == 8)
                content = inflate(packed, 0, null);
            else
                throw error("zip entry '" + name + "' uses unsupported compression method " + method);
            if (crc(content) != crc)
                throw error("zip entry '" + name + "' fails its checksum");
            if (!name.endsWith("/"))
                out.put(name, Slot.of(Core.string(f, Text.of(content))));
        }
        return out;
    }

    // Copies and deep equality --------------------------------------------------------------------
    private static boolean deep(Object a, Object b) {
        if (a == b)
            return true;
        if (a instanceof Str && b instanceof Str)
            return ((Str) a).text.equals(((Str) b).text);
        if (!(a instanceof Node) || !(b instanceof Node))
            return false;
        Node p = (Node) a, q = (Node) b;
        if (p.kind != q.kind || (p.kind == Obj.INSTANCE && p.type != q.type) ||
            (p.kind != Obj.INSTANCE && p.kind != Obj.TUPLE && p.kind != Obj.ARRAY && p.kind != Obj.BOX))
            return false;
        Slot[] x = Core.items(p), y = Core.items(q);
        if (x.length != y.length)
            return false;
        for (int i = 0; i < x.length; ++i) {
            int k = x[i].base(), l = y[i].base();
            if (k == Slot.REF || l == Slot.REF ? k != l || !deep(x[i].o, y[i].o)
                : k == Slot.REAL ? x[i].real() != y[i].real() : x[i].n != y[i].n)
                return false;
        }
        return true;
    }
    public static long fw_variant_equal(Object a, Object b) throws Fail {
        return deep(a, b) ? 1 : 0;
    }
    /** 1 marks a collection immutable; 0 only reports whether it is. */
    public static long fw_freeze(Object p, long freeze) throws Fail {
        Node n = Core.node(p);
        if (freeze != 0)
            n.frozen = true;
        return n.frozen ? 1 : 0;
    }
    /**
     * deep_copy keeps a value's shape: an object reached twice is copied once. Strings, and things
     * that are not plain data (resources, closures, markup, Java objects, and instances of classes
     * with a destructor), are shared.
     */
    private static final class Copier {
        final java.util.IdentityHashMap<Object, Node> copies = new java.util.IdentityHashMap<>();
        final List<Node.Rare[]> weaks = new ArrayList<>();
        Object copy(Object o) {
            if (!(o instanceof Node))
                return o;
            Node p = (Node) o, out = copies.get(p);
            if (out != null)
                return out;
            if (p.kind == Obj.RESOURCE || p.kind == Obj.CLOSURE || p.kind == Obj.ELEMENT ||
                (p.kind == Obj.INSTANCE && Core.destructible(p)))
                return p;
            out = Node.make(p.kind);
            copies.put(p, out);
            out.frozen = p.frozen;
            out.text = p.text;
            out.type = p.type;
            out.leaf = p.leaf;
            if (p instanceof Node.Rare) {
                var from = (Node.Rare) p;
                var to = (Node.Rare) out;
                to.errorType = from.errorType;
                if (from.json != null)
                    to.json = from.json.copy();
                if (p.kind == Obj.WEAK)
                    weaks.add(new Node.Rare[] {to, from});
            }
            synchronized (p) {
                out.slots = slots(p.slots);
                if (p instanceof Table) {
                    Table from = (Table) p, to = (Table) out;
                    to.keys = slots(from.keys);
                    to.keyKind = from.keyKind;
                    to.objectKeys = from.objectKeys;
                    to.hashMode = from.hashMode;
                    to.hashes = from.hashes.clone();
                }
            }
            return out;
        }
        private Vec slots(Vec from) {
            Vec out = from.copy();
            for (int i = 0; i < out.o.length; ++i)
                if (out.o[i] instanceof Node) {
                    Object old = out.o[i], made = copy(old);
                    if (made != old) {
                        Core.retain(made);
                        out.o[i] = made;
                        Core.release(old);
                    }
                }
            return out;
        }
    }
    public static Object fw_deep_copy(Frame f, Object p) throws Fail {
        if (!(p instanceof Node))
            return Core.fw_keep(f, p);
        Copier c = new Copier();
        Object out = c.copy(p);
        // Copies start with one reference, for the frame; the slots above counted theirs.
        for (Node made : c.copies.values())
            f.add(made);
        for (Node.Rare[] w : c.weaks) {
            Obj target = w[1].link == null ? null : w[1].link.target;
            Node copy = target == null ? null : c.copies.get(target);
            if (copy == null)
                w[0].link = w[1].link;
            else {
                if (copy.weak == null) {
                    copy.weak = new Obj.WeakCell();
                    copy.weak.target = copy;
                }
                w[0].link = copy.weak;
            }
        }
        return c.copies.containsKey(p) ? out : Core.fw_keep(f, out);
    }
}
