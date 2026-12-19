package flywheel.runtime;

import java.io.IOException;
import java.io.InputStream;
import java.net.Socket;
import java.util.ArrayList;
import java.util.List;
import java.util.Set;

/** The HTTP client (web.get, web.post, web.fetch), and what it shares with the server. */
public final class Http {
    private Http() {}
    static final int MAX_HEADERS = 64 * 1024;

    static Fail error(String message) {
        return new Fail(message, "HttpError");
    }
    static final class Header {
        final String name;
        final String value;
        Header(String name, String value) {
            this.name = name;
            this.value = value;
        }
    }
    static String trim(String s) {
        int a = 0, b = s.length();
        while (a < b && (s.charAt(a) == ' ' || s.charAt(a) == '\t'))
            ++a;
        while (b > a && (s.charAt(b - 1) == ' ' || s.charAt(b - 1) == '\t'))
            --b;
        return s.substring(a, b);
    }
    static String header(List<Header> headers, String name) {
        for (Header h : headers)
            if (h.name.equals(name))
                return h.value;
        return "";
    }
    static void put(Frame f, Table map, String name, String value, boolean join) {
        if (join) {
            Obj key = Core.string(f, name);
            int i = map.find(0, key);
            if (i >= 0 && map.slots.ref(i) instanceof Str)
                value = ((Str) map.slots.ref(i)).text + ", " + value;
        }
        map.put(name, Slot.of(Core.string(f, value)));
    }

    /** The bytes of a connection: what was read and not used yet, and the rest of its stream. */
    static final class Input {
        private final InputStream in;
        private byte[] data = new byte[16384];
        private int from, to;
        Input(InputStream in) {
            this.in = in;
        }
        /** Reads more; false at the end of the stream. */
        boolean fill() throws IOException {
            if (from > 0 && (from == to || to == data.length)) {
                System.arraycopy(data, from, data, 0, to - from);
                to -= from;
                from = 0;
            }
            if (to == data.length)
                data = java.util.Arrays.copyOf(data, data.length * 2);
            int n = in.read(data, to, data.length - to);
            if (n > 0)
                to += n;
            return n > 0;
        }
        int size() {
            return to - from;
        }
        int find(String what) {
            outer:
            for (int i = from; i + what.length() <= to; ++i) {
                for (int k = 0; k < what.length(); ++k)
                    if (data[i + k] != (byte) what.charAt(k))
                        continue outer;
                return i - from;
            }
            return -1;
        }
        String take(int count) {
            String out = Text.of(data, from, count);
            from += count;
            return out;
        }
    }

    private static final class Url {
        String scheme, host, path; // the path includes the query
        int port;
        Url(String text) {
            int colon = text.indexOf("://");
            if (colon < 0)
                throw error("URL needs a scheme such as https:// ('" + text + "')");
            scheme = Dom.lower(text.substring(0, colon));
            if (!scheme.equals("http") && !scheme.equals("https"))
                throw error("unsupported URL scheme '" + scheme + "'");
            String rest = text.substring(colon + 3), given = "";
            int end = 0;
            while (end < rest.length() && "/?#".indexOf(rest.charAt(end)) < 0)
                ++end;
            String authority = rest.substring(0, end);
            path = rest.substring(end);
            if (path.indexOf('#') >= 0)
                path = path.substring(0, path.indexOf('#'));
            if (!path.startsWith("/"))
                path = "/" + path;
            authority = authority.substring(authority.lastIndexOf('@') + 1); // credentials are not sent
            port = scheme.equals("https") ? 443 : 80;
            if (authority.startsWith("[")) {
                int close = authority.indexOf(']');
                if (close < 0)
                    throw error("invalid IPv6 host in URL '" + text + "'");
                host = authority.substring(1, close);
                if (authority.startsWith(":", close + 1))
                    given = authority.substring(close + 2);
            } else {
                int p = authority.lastIndexOf(':');
                host = p < 0 ? authority : authority.substring(0, p);
                if (p >= 0)
                    given = authority.substring(p + 1);
            }
            if (!given.isEmpty()) {
                Long n = Text.parseInt(given);
                if (n == null || n < 1 || n > 65535)
                    throw error("invalid port in URL '" + text + "'");
                port = (int) (long) n;
            }
            if (host.isEmpty())
                throw error("URL has no host ('" + text + "')");
        }
        String shownHost() {
            return host.indexOf(':') >= 0 ? "[" + host + "]" : host;
        }
    }
    private static final class Result {
        int status;
        final List<Header> headers = new ArrayList<>();
        String body = "";
    }
    private static Socket connect(Url url, double timeout) {
        try {
            return Net.connect(url.host, url.port, timeout);
        } catch (Fail e) {
            throw e.text.startsWith("cannot connect") ? error(e.text) : e;
        }
    }
    private static void more(Input in, String failure) throws IOException {
        if (!in.fill())
            throw error(failure);
    }
    private static Result once(String method, Url url, String body, List<Header> headers, double timeout) {
        String host = url.shownHost();
        if (url.port != (url.scheme.equals("https") ? 443 : 80))
            host += ":" + url.port;
        StringBuilder request = new StringBuilder(method + " " + url.path + " HTTP/1.1\r\nHost: " + host + "\r\n");
        boolean agent = false, encoding = false;
        for (Header h : headers) {
            if (h.name.indexOf('\r') >= 0 || h.name.indexOf('\n') >= 0 || h.name.indexOf(':') >= 0 ||
                h.value.indexOf('\r') >= 0 || h.value.indexOf('\n') >= 0)
                throw error("invalid header '" + h.name + "'");
            agent |= Dom.lower(h.name).equals("user-agent");
            encoding |= Dom.lower(h.name).equals("accept-encoding");
            request.append(h.name).append(": ").append(h.value).append("\r\n");
        }
        if (!agent)
            request.append("User-Agent: Flywheel\r\n");
        if (!encoding)
            request.append("Accept-Encoding: gzip, deflate\r\n");
        if (!body.isEmpty() || Set.of("POST", "PUT", "PATCH").contains(method))
            request.append("Content-Length: ").append(body.length()).append("\r\n");
        request.append("Connection: close\r\n\r\n").append(body);
        Socket socket = connect(url, timeout);
        try {
            if (url.scheme.equals("https"))
                socket = Tls.connect(socket, url.host, url.port);
            try {
                var out = socket.getOutputStream();
                out.write(Text.raw(request.toString()));
                out.flush();
            } catch (IOException e) {
                throw error("connection failed while sending the request");
            }
            return read(new Input(socket.getInputStream()), method);
        } catch (IOException e) {
            throw error("connection failed or timed out while reading the response");
        } finally {
            Net.close(socket);
        }
    }
    private static Result read(Input in, String method) throws IOException {
        int end;
        while ((end = in.find("\r\n\r\n")) < 0) {
            if (in.size() > MAX_HEADERS)
                throw error("response headers are too large");
            more(in, "connection closed before the response headers ended");
        }
        String[] lines = in.take(end + 4).split("\r?\n");
        if (!lines[0].startsWith("HTTP/") || lines[0].length() < 12)
            throw error("invalid HTTP status line");
        Result r = new Result();
        for (int i = 9; i < lines[0].length() && Text.digit(lines[0].charAt(i)) && r.status < 100000; ++i)
            r.status = r.status * 10 + lines[0].charAt(i) - '0';
        for (int i = 1; i < lines.length; ++i) {
            int colon = lines[i].indexOf(':');
            if (colon >= 0)
                r.headers.add(new Header(Dom.lower(trim(lines[i].substring(0, colon))), trim(lines[i].substring(colon + 1))));
        }
        String length = header(r.headers, "content-length");
        if (method.equals("HEAD") || r.status == 204 || r.status == 304 || (r.status >= 100 && r.status < 200))
            return r;
        if (Dom.lower(header(r.headers, "transfer-encoding")).contains("chunked")) {
            StringBuilder body = new StringBuilder();
            for (;;) {
                int line;
                while ((line = in.find("\r\n")) < 0)
                    more(in, "connection closed inside a chunked body");
                String text = in.take(line + 2);
                long size = 0;
                for (int i = 0; i < text.length() && Text.hexDigit(text.charAt(i)) >= 0 && size < 1L << 32; ++i)
                    size = size * 16 + Text.hexDigit(text.charAt(i));
                if (size == 0)
                    break;
                if (body.length() + size > Integer.MAX_VALUE - 64)
                    throw error("response body is too large");
                while (in.size() < size + 2)
                    more(in, "connection closed inside a chunked body");
                body.append(in.take((int) size));
                in.take(2);
            }
            r.body = body.toString();
        } else if (!length.isEmpty()) {
            Long size = Text.parseUnsigned(length);
            if (size != null && (size < 0 || size > Integer.MAX_VALUE - 64))
                throw error("response body is too large");
            while (size != null && in.size() < size)
                more(in, "connection closed before the response body ended");
            r.body = in.take(size == null ? 0 : (int) (long) size);
        } else {
            while (in.fill())
                if (in.size() > Integer.MAX_VALUE / 2)
                    throw error("response body is too large");
            r.body = in.take(in.size());
        }
        String encoding = Dom.lower(header(r.headers, "content-encoding"));
        if (encoding.equals("gzip") || encoding.equals("x-gzip"))
            r.body = Text.of(Codec.gunzip(Text.raw(r.body)));
        else if (encoding.equals("deflate")) {
            // Servers send either zlib-wrapped or raw deflate data.
            byte[] data = Text.raw(r.body);
            try {
                r.body = Text.of(Codec.unzlib(data));
            } catch (Fail e) {
                r.body = Text.of(Codec.inflate(data, 0, null));
            }
        }
        return r;
    }
    /** Follows up to 10 redirects; 303 (and 301/302 after POST) continue as GET without a body. */
    private static Result fetch(String method, String address, String body, List<Header> headers, double timeout) {
        for (int redirects = 0;; ++redirects) {
            Url url = new Url(address);
            Result r = once(method, url, body, headers, timeout);
            String location = header(r.headers, "location");
            int s = r.status;
            if ((s != 301 && s != 302 && s != 303 && s != 307 && s != 308) || location.isEmpty())
                return r;
            if (redirects == 10)
                throw error("too many redirects");
            if (!location.contains("://")) {
                String origin = url.scheme + "://" + url.shownHost() + ":" + url.port;
                if (location.startsWith("//"))
                    location = url.scheme + ":" + location;
                else if (location.startsWith("/"))
                    location = origin + location;
                else {
                    String path = url.path.indexOf('?') < 0 ? url.path : url.path.substring(0, url.path.indexOf('?'));
                    location = origin + path.substring(0, path.lastIndexOf('/') + 1) + location;
                }
            }
            if (s == 303 || ((s == 301 || s == 302) && method.equals("POST"))) {
                method = "GET";
                body = "";
                headers.removeIf(h -> Dom.lower(h.name).equals("content-type"));
            }
            // Credentials are not forwarded to another host.
            if (!new Url(location).host.equals(url.host))
                headers.removeIf(h -> Set.of("authorization", "cookie").contains(Dom.lower(h.name)));
            address = location;
        }
    }
    public static void fw_http_fetch(Frame f, Object method, Object url, Object body, Object headers, double timeout,
                                     Object response) throws Fail {
        Table given = Table.of(headers);
        var request = new ArrayList<Header>();
        synchronized (given) {
            for (int i = 0; i < given.keys.size; ++i)
                request.add(new Header(Core.text(given.keys.ref(i)), Core.text(given.slots.ref(i))));
        }
        Result r = fetch(Core.text(method).toUpperCase(java.util.Locale.ROOT), Core.text(url), Core.text(body), request, timeout);
        Table map = Table.strings(f);
        for (Header h : r.headers)
            put(f, map, h.name, h.value, true);
        Core.fw_set_int(response, 0, r.status, Slot.INT);
        Core.fw_set_object(response, 1, Core.string(f, r.body));
        Core.fw_set_object(response, 2, map);
    }
}
