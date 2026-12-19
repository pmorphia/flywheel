package flywheel.runtime;

import java.io.IOException;
import java.lang.invoke.MethodHandle;
import java.net.InetSocketAddress;
import java.net.ServerSocket;
import java.net.Socket;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.List;
import java.util.Map;
import java.util.concurrent.LinkedBlockingQueue;
import java.util.concurrent.SynchronousQueue;
import javax.net.ssl.SSLContext;
import javax.net.ssl.SSLSocket;

/**
 * HTTP listeners, routing, requests, and responses. A thread per connection reads requests and
 * writes responses; handlers run one at a time on the thread that serves (web.wait, or the end of
 * the program), or on the threads of web.workers.
 */
public final class Web {
    private Web() {}
    private static final int MAX_BODY = 8 * 1024 * 1024, IDLE = 15000;

    private static final class Route {
        String method, pattern;
        List<String> segments;
        Object handler; // a closure, or null
        long arity;
        Path directory; // of static files
        Object page;    // fixed markup (flywheel --serve)
    }
    private static final class Server {
        ServerSocket socket;
        int port;
        String host;
        volatile SSLContext tls;
        final List<Route> routes = new java.util.concurrent.CopyOnWriteArrayList<>();
        String url() {
            return (tls != null ? "https" : "http") + "://" + (host.indexOf(':') >= 0 ? "[" + host + "]" : host) + ":" + port;
        }
    }
    private static final class Request {
        Server server;
        String method, target, version, body = "", remote;
        final List<Http.Header> headers = new ArrayList<>();
        boolean keepAlive;
        final SynchronousQueue<Response> answer = new SynchronousQueue<>();
    }
    private static final class Response {
        int status = 200;
        String body = "", type = "text/plain; charset=utf-8";
        final List<Http.Header> headers = new ArrayList<>();
        static Response plain(int status) {
            Response r = new Response();
            r.status = status;
            r.body = reason(status);
            return r;
        }
        byte[] bytes(boolean head, boolean keepAlive) {
            StringBuilder out = new StringBuilder("HTTP/1.1 " + status + " " + reason(status) + "\r\nContent-Type: " +
                                                  type + "\r\nContent-Length: " + body.length());
            for (Http.Header h : headers)
                out.append("\r\n").append(h.name).append(": ").append(h.value);
            out.append(keepAlive ? "\r\nConnection: keep-alive\r\n\r\n" : "\r\nConnection: close\r\n\r\n");
            return Text.raw(out + (head ? "" : body));
        }
    }
    private static final Map<Integer, String> REASONS = Map.ofEntries(Map.entry(200, "OK"), Map.entry(201, "Created"),
        Map.entry(204, "No Content"), Map.entry(301, "Moved Permanently"), Map.entry(302, "Found"),
        Map.entry(303, "See Other"), Map.entry(304, "Not Modified"), Map.entry(307, "Temporary Redirect"),
        Map.entry(308, "Permanent Redirect"), Map.entry(400, "Bad Request"), Map.entry(401, "Unauthorized"),
        Map.entry(403, "Forbidden"), Map.entry(404, "Not Found"), Map.entry(405, "Method Not Allowed"),
        Map.entry(409, "Conflict"), Map.entry(413, "Payload Too Large"), Map.entry(422, "Unprocessable Content"),
        Map.entry(431, "Request Header Fields Too Large"), Map.entry(500, "Internal Server Error"),
        Map.entry(501, "Not Implemented"), Map.entry(503, "Service Unavailable"));
    private static final Map<String, String> TYPES = Map.ofEntries(Map.entry(".html", "text/html; charset=utf-8"),
        Map.entry(".htm", "text/html; charset=utf-8"), Map.entry(".css", "text/css; charset=utf-8"),
        Map.entry(".js", "text/javascript; charset=utf-8"), Map.entry(".mjs", "text/javascript; charset=utf-8"),
        Map.entry(".json", "application/json"), Map.entry(".txt", "text/plain; charset=utf-8"),
        Map.entry(".svg", "image/svg+xml"), Map.entry(".png", "image/png"), Map.entry(".jpg", "image/jpeg"),
        Map.entry(".jpeg", "image/jpeg"), Map.entry(".gif", "image/gif"), Map.entry(".webp", "image/webp"),
        Map.entry(".ico", "image/x-icon"), Map.entry(".woff", "font/woff"), Map.entry(".woff2", "font/woff2"),
        Map.entry(".wasm", "application/wasm"), Map.entry(".pdf", "application/pdf"));

    private static String reason(int status) {
        return REASONS.getOrDefault(status, "Status");
    }

    // State ---------------------------------------------------------------------------------------
    private static final List<Server> servers = new ArrayList<>();
    private static final java.util.Set<Socket> connections = java.util.concurrent.ConcurrentHashMap.newKeySet();
    private static final LinkedBlockingQueue<Request> jobs = new LinkedBlockingQueue<>();
    private static final Request STOP = new Request();
    private static volatile boolean running;
    private static int workers;

    // Paths ---------------------------------------------------------------------------------------
    private static String encoded(String path) {
        StringBuilder out = new StringBuilder();
        String hex = "0123456789ABCDEF";
        for (int i = 0; i < path.length(); ++i) {
            char c = path.charAt(i);
            if (c == '%' && i + 2 < path.length() && Text.hexDigit(path.charAt(i + 1)) >= 0 &&
                Text.hexDigit(path.charAt(i + 2)) >= 0) {
                out.append('%').append(hex.charAt(Text.hexDigit(path.charAt(i + 1))))
                    .append(hex.charAt(Text.hexDigit(path.charAt(i + 2))));
                i += 2;
            } else if (Text.digit(c) || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                       "/-._~!$&'()*+,;=:@".indexOf(c) >= 0)
                out.append(c);
            else
                out.append('%').append(hex.charAt(c >> 4)).append(hex.charAt(c & 15));
        }
        return out.toString();
    }
    private static String decoded(String text, boolean plus) {
        StringBuilder out = new StringBuilder();
        for (int i = 0; i < text.length(); ++i) {
            char c = text.charAt(i);
            if (c == '%' && i + 2 < text.length() && Text.hexDigit(text.charAt(i + 1)) >= 0 &&
                Text.hexDigit(text.charAt(i + 2)) >= 0) {
                out.append((char) (Text.hexDigit(text.charAt(i + 1)) * 16 + Text.hexDigit(text.charAt(i + 2))));
                i += 2;
            } else
                out.append(plus && c == '+' ? ' ' : c);
        }
        return out.toString();
    }
    private static List<String> segments(String path) {
        var out = new ArrayList<String>();
        for (int begin = 1; begin <= path.length();) {
            int end = path.indexOf('/', begin);
            if (end < 0)
                end = path.length();
            out.add(path.substring(begin, end));
            begin = end + 1;
        }
        return out;
    }
    private static void form(Frame f, Table map, String text) {
        for (String pair : text.split("&"))
            if (!pair.isEmpty()) {
                int equals = pair.indexOf('=');
                Http.put(f, map, decoded(equals < 0 ? pair : pair.substring(0, equals), true),
                         equals < 0 ? "" : decoded(pair.substring(equals + 1), true), false);
            }
    }
    private static boolean matches(Route route, List<String> segments, List<Http.Header> params) {
        params.clear();
        var pattern = route.segments;
        for (int i = 0; i < pattern.size(); ++i) {
            String p = pattern.get(i);
            if (p.equals("*") && i + 1 == pattern.size()) {
                var rest = new ArrayList<String>();
                for (int j = i; j < segments.size(); ++j)
                    rest.add(decoded(segments.get(j), false));
                params.add(new Http.Header("*", String.join("/", rest)));
                return true;
            }
            if (i >= segments.size())
                return false;
            if (p.startsWith(":")) {
                if (segments.get(i).isEmpty())
                    return false;
                params.add(new Http.Header(p.substring(1), decoded(segments.get(i), false)));
            } else if (!p.equals(segments.get(i)))
                return false;
        }
        return pattern.size() == segments.size();
    }

    // Responses -----------------------------------------------------------------------------------
    private static boolean line(String text) {
        return text.indexOf('\r') < 0 && text.indexOf('\n') < 0;
    }
    private static Response response(Object result) {
        if (result == null)
            throw new Fail("HTTP handler returned null");
        Response r = new Response();
        if (result instanceof Node.Element) {
            StringBuilder out = new StringBuilder();
            Dom.render(result, out);
            r.body = out.toString();
            r.type = "text/html; charset=utf-8";
            return r;
        }
        if (result instanceof Str) {
            r.body = ((Str) result).text;
            return r;
        }
        if (!(result instanceof Node) || !((Node) result).text.equals("web.response") || ((Node) result).slots.size != 3)
            throw new Fail("HTTP handler returned an unsupported value");
        Node n = (Node) result;
        long status = n.slots.number(0);
        if (status < 100 || status > 599)
            throw new Fail("HTTP status " + status + " is outside 100..599");
        r.status = (int) status;
        r.body = n.fieldText(1);
        if (n.slots.ref(2) instanceof Table) {
            Table headers = (Table) n.slots.ref(2);
            for (int i = 0; i < headers.keys.size; ++i) {
                String name = Core.text(headers.keys.ref(i)), value = headers.fieldText(i), key = Dom.lower(name);
                if (name.isEmpty() || !line(name) || !line(value) || name.indexOf(':') >= 0)
                    throw new Fail("invalid HTTP response header '" + name + "'");
                if (key.equals("content-type"))
                    r.type = value;
                else if (!key.equals("content-length") && !key.equals("connection"))
                    r.headers.add(new Http.Header(name, value));
            }
        }
        return r;
    }
    private static Response file(Path directory, String relative) {
        Path path = directory;
        for (String s : segments("/" + relative)) {
            if (s.isEmpty() || s.equals("."))
                continue;
            if (s.equals("..") || s.indexOf('\\') >= 0 || s.indexOf('\0') >= 0 || s.indexOf(':') >= 0)
                return Response.plain(404);
            path = path.resolve(Text.unicode(s));
        }
        if (Files.isDirectory(path))
            path = path.resolve("index.html");
        if (!Files.isRegularFile(path))
            return Response.plain(404);
        try {
            Response r = new Response();
            r.body = Text.of(Files.readAllBytes(path));
            String name = Dom.lower(Text.bytes(path.getFileName().toString()));
            int dot = name.lastIndexOf('.');
            r.type = TYPES.getOrDefault(dot <= 0 ? "" : name.substring(dot), "application/octet-stream");
            return r;
        } catch (IOException e) {
            return Response.plain(404);
        }
    }
    /** Runs the matching route; null when a handler raised an error, which stays pending. */
    private static Response handle(Request q) {
        Frame f = new Frame();
        try {
            int mark = q.target.indexOf('?');
            String target = mark < 0 ? q.target : q.target.substring(0, mark);
            var segments = segments(encoded(target));
            var params = new ArrayList<Http.Header>();
            var allowed = new ArrayList<String>();
            Route route = null;
            for (Route r : q.server.routes) {
                if (!matches(r, segments, params))
                    continue;
                if (r.method.equals("*") || r.method.equals(q.method) || (r.method.equals("GET") && q.method.equals("HEAD"))) {
                    route = r;
                    break;
                }
                if (!allowed.contains(r.method))
                    allowed.add(r.method);
            }
            if (route == null) {
                Response r = Response.plain(allowed.isEmpty() ? 404 : 405);
                if (!allowed.isEmpty())
                    r.headers.add(new Http.Header("Allow", String.join(", ", allowed)));
                return r;
            }
            if (route.directory != null)
                return file(route.directory, params.isEmpty() ? "" : params.get(params.size() - 1).value);
            if (route.page != null)
                return response(route.page);
            MethodHandle code = Core.fw_closure_code(route.handler);
            Object result;
            if (route.arity == 0)
                result = (Object) code.invokeExact(route.handler);
            else {
                Table headers = Table.strings(f), query = Table.strings(f), form = Table.strings(f), named = Table.strings(f);
                for (var h : q.headers)
                    Http.put(f, headers, h.name, h.value, true);
                form(f, query, mark < 0 ? "" : q.target.substring(mark + 1));
                for (var p : params)
                    Http.put(f, named, p.name, p.value, false);
                if (Dom.lower(Http.header(q.headers, "content-type")).startsWith("application/x-www-form-urlencoded"))
                    form(f, form, q.body);
                Node o = Core.instance(f, "web.request", "method,path,query,headers,body,params,form,remote");
                for (Object field : new Object[] {Core.string(f, q.method), Core.string(f, decoded(target, false)), query,
                         headers, Core.string(f, q.body), named, form, Core.string(f, q.remote)}) {
                    Core.retain(field);
                    o.slots.addRef(field);
                }
                result = (Object) code.invokeExact(route.handler, (Object) o);
            }
            try {
                return Core.failed() ? null : response(result);
            } finally {
                Core.release(result);
            }
        } catch (StackOverflowError e) {
            throw e;
        } catch (Throwable t) {
            throw Core.rethrow(t);
        } finally {
            f.sweep();
        }
    }

    // Connections ---------------------------------------------------------------------------------
    /** Reads one request: 0 at the end of the stream, 1 when complete, or an HTTP error status. */
    private static int read(Http.Input in, Request q) throws IOException {
        int end;
        while ((end = in.find("\r\n\r\n")) < 0) {
            if (in.size() > Http.MAX_HEADERS)
                return 431;
            if (!in.fill())
                return 0;
        }
        if (end > Http.MAX_HEADERS)
            return 431;
        String[] lines = in.take(end + 4).split("\r\n");
        int first = lines[0].indexOf(' '), second = first < 0 ? -1 : lines[0].indexOf(' ', first + 1);
        if (second < 0)
            return 400;
        q.method = lines[0].substring(0, first);
        q.target = lines[0].substring(first + 1, second);
        q.version = lines[0].substring(second + 1);
        if (!q.target.startsWith("/"))
            return 400;
        q.keepAlive = q.version.equals("HTTP/1.1");
        long length = 0;
        boolean chunked = false;
        for (int i = 1; i < lines.length; ++i) {
            int colon = lines[i].indexOf(':');
            if (colon <= 0)
                return 400;
            String name = Dom.lower(lines[i].substring(0, colon)), value = Http.trim(lines[i].substring(colon + 1));
            q.headers.add(new Http.Header(name, value));
            if (name.equals("content-length")) {
                Long n = Text.parseUnsigned(value);
                if (n == null)
                    return 400;
                length = n < 0 ? Long.MAX_VALUE : n;
            } else if (name.equals("transfer-encoding")) {
                if (!Dom.lower(value).equals("chunked"))
                    return 501;
                chunked = true;
            } else if (name.equals("connection")) {
                String option = Dom.lower(value);
                if (option.contains("close"))
                    q.keepAlive = false;
                else if (option.contains("keep-alive"))
                    q.keepAlive = true;
            }
        }
        if (!chunked) {
            if (length > MAX_BODY)
                return 413;
            while (in.size() < length)
                if (!in.fill())
                    return 0;
            q.body = in.take((int) length);
            return 1;
        }
        // Each chunk is "size[;extensions]\r\ndata\r\n"; a zero size ends the body.
        StringBuilder body = new StringBuilder();
        for (;;) {
            int line;
            while ((line = in.find("\r\n")) < 0) {
                if (in.size() > 1024)
                    return 400;
                if (!in.fill())
                    return 0;
            }
            String text = in.take(line + 2).substring(0, line);
            int semicolon = text.indexOf(';');
            text = semicolon < 0 ? text : text.substring(0, semicolon);
            long size = text.isEmpty() ? -1 : 0;
            for (int i = 0; i < text.length() && size >= 0; ++i)
                size = Text.hexDigit(text.charAt(i)) < 0 ? -1 : Math.min(size * 16 + Text.hexDigit(text.charAt(i)), 1L << 40);
            if (size < 0)
                return 400;
            if (body.length() + size > MAX_BODY)
                return 413;
            if (size == 0) {
                // trailers, up to an empty line
                for (;;) {
                    while ((line = in.find("\r\n")) < 0) {
                        if (in.size() > Http.MAX_HEADERS)
                            return 431;
                        if (!in.fill())
                            return 0;
                    }
                    in.take(line + 2);
                    if (line == 0)
                        break;
                }
                q.body = body.toString();
                return 1;
            }
            while (in.size() < size + 2)
                if (!in.fill())
                    return 0;
            body.append(in.take((int) size));
            if (!in.take(2).equals("\r\n"))
                return 400;
        }
    }
    private static void converse(Server server, Socket accepted) {
        Socket socket = accepted;
        try {
            socket.setTcpNoDelay(true);
            socket.setSoTimeout(IDLE);
            String remote = Net.text(((InetSocketAddress) socket.getRemoteSocketAddress()).getAddress());
            SSLContext tls = server.tls;
            if (tls != null) {
                SSLSocket s = (SSLSocket) tls.getSocketFactory().createSocket(socket, null, socket.getPort(), true);
                s.setUseClientMode(false);
                socket = s;
            }
            var in = new Http.Input(socket.getInputStream());
            var out = socket.getOutputStream();
            for (boolean open = true; open;) {
                Request q = new Request();
                q.server = server;
                q.remote = remote;
                int status = read(in, q);
                if (status == 0)
                    return;
                Response r;
                if (status == 1) {
                    jobs.add(q);
                    r = q.answer.take();
                    open = q.keepAlive;
                } else {
                    r = Response.plain(status);
                    open = false;
                }
                out.write(r.bytes("HEAD".equals(q.method), open));
                out.flush();
            }
        } catch (IOException | InterruptedException e) {
            // the client went away, was idle too long, or the server stopped
        } finally {
            connections.remove(accepted);
            Net.close(socket);
            Net.close(accepted);
        }
    }
    private static Thread thread(String name, long stack, Runnable body) {
        Thread t = new Thread(null, body, name, stack);
        t.setDaemon(true);
        t.start();
        return t;
    }
    private static void accept(Server server) {
        for (;;)
            try {
                Socket s = server.socket.accept();
                connections.add(s);
                thread("flywheel-connection", 1 << 19, () -> converse(server, s));
            } catch (IOException e) {
                if (server.socket.isClosed())
                    return;
            }
    }
    /** Handles requests until STOP arrives; false when a handler's error is pending. */
    private static boolean work(boolean tolerant) {
        for (;;)
            try {
                Request q = jobs.take();
                if (q == STOP) {
                    jobs.add(STOP); // for the other workers
                    return true;
                }
                Response r;
                try {
                    r = handle(q);
                } catch (RuntimeException e) {
                    if (!tolerant)
                        throw e;
                    r = Response.plain(500);
                    q.keepAlive = false;
                }
                if (r == null)
                    return false;
                q.answer.put(r);
            } catch (InterruptedException e) {
                return true;
            }
    }
    public static void fw_web_shutdown() {
        synchronized (servers) {
            for (Server s : servers) {
                Net.close(s.socket);
                for (Route r : s.routes) {
                    Core.release(r.handler);
                    Core.release(r.page);
                }
            }
            servers.clear();
        }
        for (Socket s : connections)
            Net.close(s);
        if (running)
            jobs.add(STOP);
    }
    public static void fw_web_wait() throws Fail {
        synchronized (servers) {
            if (servers.isEmpty())
                return;
            if (running)
                throw new Fail("web.wait cannot be called from an HTTP handler");
            running = true;
            Out.flush();
            for (Server s : servers)
                thread("flywheel-listener", 1 << 18, () -> accept(s));
        }
        boolean ok = false;
        try {
            if (workers <= 1)
                ok = work(false);
            else {
                var failed = new LinkedBlockingQueue<Object[]>();
                var pool = new ArrayList<Thread>();
                for (int i = 0; i < workers; ++i) {
                    Core.threadStarts();
                    pool.add(thread("flywheel-worker", Threads.STACK, () -> {
                        try {
                            Object[] error = {null, null};
                            if (!work(true)) {
                                Core.State s = Core.state();
                                error = new Object[] {s.type, s.value};
                                Core.retain(s.value);
                                s.clear();
                                jobs.add(STOP);
                            }
                            Core.Borrowed.clear();
                            failed.add(error);
                        } catch (StackOverflowError e) {
                            Report.overflow();
                        } finally {
                            Core.threadEnds();
                        }
                    }));
                }
                ok = true;
                for (Thread ignored : pool) {
                    Object[] error = failed.take();
                    if (error[1] != null) {
                        if (ok)
                            Core.state().set((String) error[0], error[1]);
                        Core.release(error[1]);
                        ok = false;
                    }
                }
            }
        } catch (InterruptedException e) {
            ok = true;
        } finally {
            running = false;
            jobs.clear();
            if (!ok)
                fw_web_shutdown();
        }
    }

    // Registration --------------------------------------------------------------------------------
    private static Server listener(long port, String host) {
        if (port < 0 || port > 65535)
            throw new Fail("HTTP port must be in 0..65535");
        synchronized (servers) {
            for (Server s : servers)
                if (port != 0 && s.port == port) {
                    if (!s.host.equals(host))
                        throw new Fail("HTTP port " + port + " is already bound to " + s.host);
                    return s;
                }
            Server s = new Server();
            try {
                s.socket = Net.listen(host, port);
            } catch (Fail e) {
                throw new Fail("cannot resolve HTTP host '" + host + "'");
            } catch (IOException e) {
                throw new Fail("cannot bind HTTP port " + port + " on " + host);
            }
            s.port = s.socket.getLocalPort();
            s.host = host;
            servers.add(s);
            if (running)
                thread("flywheel-listener", 1 << 18, () -> accept(s));
            return s;
        }
    }
    private static String add(Route entry, String method, String route, long port, String host) {
        if (!route.startsWith("/"))
            throw new Fail("HTTP route must start with '/'");
        if (method.isEmpty() || !line(method) || method.indexOf(' ') >= 0)
            throw new Fail("invalid HTTP method '" + method + "'");
        entry.method = method;
        entry.pattern = encoded(route);
        entry.segments = segments(entry.pattern);
        int star = entry.segments.indexOf("*");
        if (star >= 0 && star + 1 != entry.segments.size())
            throw new Fail("'*' is only allowed as the last HTTP route segment");
        Server server = listener(port, host);
        for (Route r : server.routes)
            if (r.pattern.equals(entry.pattern) && r.method.equals(method))
                throw new Fail("duplicate HTTP route " + method + " " + route);
        Core.retain(entry.handler);
        Core.retain(entry.page);
        server.routes.add(entry);
        return server.url() + entry.pattern;
    }
    public static void fw_web_workers(long count) throws Fail {
        if (count < 0 || count > 1024)
            throw new Fail("web.workers expects 0..1024 threads");
        if (running)
            throw new Fail("web.workers must be called before serving starts");
        workers = (int) count;
    }
    public static Obj fw_serve(Frame f, Object method, Object route, Object handler, long arity, long port, Object host)
        throws Fail {
        Route r = new Route();
        r.handler = handler;
        r.arity = arity;
        return Core.string(f, add(r, Core.text(method), Core.text(route), port, Core.text(host)));
    }
    public static Obj fw_serve_static(Frame f, Object route, Object directory, long port, Object host) throws Fail {
        Path root = flywheel.runtime.Files.path(Core.text(directory));
        if (!Files.isDirectory(root))
            throw new Fail("static directory '" + Core.text(directory) + "' does not exist", "FileError");
        Route r = new Route();
        r.directory = root.toAbsolutePath();
        String prefix = Core.text(route);
        String url = add(r, "GET", (prefix.endsWith("/") ? prefix : prefix + "/") + "*", port, Core.text(host));
        return Core.string(f, url.substring(0, url.length() - 1));
    }
    /** flywheel --serve: answers GET / with the markup a program returned at top level. */
    public static Obj fw_serve_page(Frame f, Object tree, long port, Object host) throws Fail {
        Route r = new Route();
        r.page = tree;
        return Core.string(f, add(r, "GET", "/", port, Core.text(host)));
    }
    public static Obj fw_web_tls(Frame f, Object certificate, Object key, long port, Object host) throws Fail {
        Server s = listener(port, Core.text(host));
        s.tls = Tls.server(Core.text(certificate), Core.text(key));
        return Core.string(f, s.url());
    }
}
