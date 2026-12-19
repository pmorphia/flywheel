package flywheel.runtime;

import java.io.IOException;
import java.net.Inet6Address;
import java.net.InetAddress;
import java.net.InetSocketAddress;
import java.net.ServerSocket;
import java.net.Socket;
import java.net.SocketException;
import java.net.SocketTimeoutException;
import java.net.StandardSocketOptions;
import java.net.UnknownHostException;
import java.nio.ByteBuffer;
import java.nio.channels.DatagramChannel;
import java.nio.channels.SelectionKey;
import java.nio.channels.Selector;
import java.util.ArrayList;

/** The net module: blocking TCP sockets, and UDP sockets that never block. */
public final class Net {
    private Net() {}

    static Fail failure(String text) {
        return new Fail(text, "NetworkError");
    }
    static String why(IOException e) {
        if (e instanceof SocketTimeoutException)
            return "Resource temporarily unavailable";
        String text = String.valueOf(e.getMessage());
        int detail = text.indexOf(" (");
        return Text.bytes(detail > 0 ? text.substring(0, detail) : text);
    }
    static InetAddress[] resolve(String host, long port, boolean passive) {
        if (port < 0 || port > 65535)
            throw failure("port must be in 0..65535");
        try {
            if (host.isEmpty())
                return passive ? new InetAddress[] {new InetSocketAddress(0).getAddress()}
                               : new InetAddress[] {InetAddress.getLoopbackAddress()};
            return InetAddress.getAllByName(Text.unicode(host));
        } catch (UnknownHostException e) {
            throw failure("cannot resolve '" + host + "': Name or service not known");
        }
    }
    static String text(InetAddress a) {
        String s = a.getHostAddress();
        if (!(a instanceof Inet6Address))
            return s;
        // Java writes every group; shorten the longest run of zero groups, as C libraries do.
        String zone = "";
        if (s.indexOf('%') >= 0) {
            zone = s.substring(s.indexOf('%'));
            s = s.substring(0, s.indexOf('%'));
        }
        String[] groups = s.split(":");
        int best = -1, length = 1;
        for (int i = 0; i < groups.length; ++i) {
            int j = i;
            while (j < groups.length && groups[j].equals("0"))
                ++j;
            if (j - i > length) {
                best = i;
                length = j - i;
            }
        }
        if (best < 0)
            return s + zone;
        var head = new ArrayList<String>();
        var tail = new ArrayList<String>();
        for (int i = 0; i < groups.length; ++i)
            if (i < best)
                head.add(groups[i]);
            else if (i >= best + length)
                tail.add(groups[i]);
        return String.join(":", head) + "::" + String.join(":", tail) + zone;
    }
    static String text(InetSocketAddress a) {
        InetAddress host = a.getAddress();
        return (host instanceof Inet6Address ? "[" + text(host) + "]" : text(host)) + ":" + a.getPort();
    }

    // TCP -----------------------------------------------------------------------------------------
    private static final class Stream implements AutoCloseable {
        final Socket socket;
        String buffered = ""; // bytes read past a line
        Stream(Socket socket) throws SocketException {
            this.socket = socket;
            socket.setTcpNoDelay(true);
        }
        @Override public void close() throws IOException {
            socket.close();
        }
    }
    private static final class Listener implements AutoCloseable {
        final ServerSocket socket;
        Listener(ServerSocket socket) {
            this.socket = socket;
        }
        @Override public void close() throws IOException {
            socket.close();
        }
    }
    private static Object resource(Object o) {
        return o instanceof Node.Rare ? ((Node.Rare) o).resource : null;
    }
    private static Stream stream(Object o) {
        if (!(resource(o) instanceof Stream))
            throw failure("expected net.socket");
        Stream s = (Stream) resource(o);
        if (s.socket.isClosed())
            throw failure("socket is closed");
        return s;
    }
    public static Obj fw_net_resolve(Frame f, Object host) throws Fail {
        var out = new ArrayList<String>();
        for (InetAddress a : resolve(Core.text(host), 0, false))
            if (!out.contains(text(a)))
                out.add(text(a));
        return Strings.array(f, out);
    }
    private static int millis(double seconds) {
        return seconds > 0 ? (int) Math.max(1, Math.min(seconds * 1000, Integer.MAX_VALUE)) : 0;
    }
    static Socket connect(String host, long port, double timeout) {
        IOException last = null;
        for (InetAddress a : resolve(host, port, false)) {
            Socket s = new Socket();
            try {
                s.connect(new InetSocketAddress(a, (int) port), millis(timeout));
                s.setSoTimeout(millis(timeout));
                return s;
            } catch (IOException e) {
                last = e;
                close(s);
            }
        }
        throw failure("cannot connect to " + host + ":" + port + ": " + (last == null ? "no address" : why(last)));
    }
    static void close(AutoCloseable c) {
        try {
            c.close();
        } catch (Exception e) {
            // closing is all that was wanted
        }
    }
    public static Obj fw_net_connect(Frame f, Object host, long port, double timeout) throws Fail {
        try {
            return Files.resource(f, "net.socket", new Stream(connect(Core.text(host), port, timeout)));
        } catch (SocketException e) {
            throw failure("cannot connect to " + Core.text(host) + ":" + port + ": " + why(e));
        }
    }
    static ServerSocket listen(String host, long port) throws IOException {
        IOException last = null;
        for (InetAddress a : resolve(host, port, true)) {
            ServerSocket s = new ServerSocket();
            try {
                if (!Files.WINDOWS)
                    s.setReuseAddress(true);
                s.bind(new InetSocketAddress(a, (int) port), 128);
                return s;
            } catch (IOException e) {
                last = e;
                close(s);
            }
        }
        throw last == null ? new IOException("no address") : last;
    }
    public static Obj fw_net_listen(Frame f, Object host, long port) throws Fail {
        try {
            return Files.resource(f, "net.listener", new Listener(listen(Core.text(host), port)));
        } catch (IOException e) {
            throw failure("cannot listen on " + Core.text(host) + ":" + port + ": " + why(e));
        }
    }
    public static Obj fw_net_accept(Frame f, Object listener) throws Fail {
        if (!(resource(listener) instanceof Listener))
            throw failure("expected net.listener");
        Listener l = (Listener) resource(listener);
        if (l.socket.isClosed())
            throw failure("socket is closed");
        try {
            return Files.resource(f, "net.socket", new Stream(l.socket.accept()));
        } catch (IOException e) {
            throw failure("accept failed: " + why(e));
        }
    }
    private static InetSocketAddress local(Object o, boolean peer) {
        Object r = resource(o);
        try {
            if (r instanceof Stream && !((Stream) r).socket.isClosed()) {
                Socket s = ((Stream) r).socket;
                return (InetSocketAddress) (peer ? s.getRemoteSocketAddress() : s.getLocalSocketAddress());
            }
            if (r instanceof Listener && !((Listener) r).socket.isClosed() && !peer)
                return (InetSocketAddress) ((Listener) r).socket.getLocalSocketAddress();
            if (r instanceof Packets && ((Packets) r).channel.isOpen() && !peer)
                return (InetSocketAddress) ((Packets) r).channel.getLocalAddress();
        } catch (IOException e) {
            throw failure("cannot read socket address");
        }
        throw failure(peer && (r instanceof Listener || r instanceof Packets) ? "cannot read socket address" : "socket is closed");
    }
    public static Obj fw_net_address(Frame f, Object o, long peer) throws Fail {
        return Core.string(f, text(local(o, peer != 0)));
    }
    public static long fw_net_port(Object o) throws Fail {
        return local(o, false).getPort();
    }
    public static void fw_net_send(Object socket, Object text) throws Fail {
        try {
            stream(socket).socket.getOutputStream().write(Text.raw(Core.text(text)));
        } catch (IOException e) {
            throw failure("send failed: " + why(e));
        }
    }
    private static boolean fill(Stream s) {
        byte[] chunk = new byte[8192];
        try {
            int n = s.socket.getInputStream().read(chunk);
            if (n > 0)
                s.buffered += Text.of(chunk, 0, n);
            return n > 0;
        } catch (IOException e) {
            throw failure("receive failed: " + why(e));
        }
    }
    /**
     * Receives up to `limit` bytes, "" at the end of the stream; or with `line`, one line, null at
     * the end.
     */
    public static Obj fw_net_receive(Frame f, Object socket, long limit, long line) throws Fail {
        Stream s = stream(socket);
        if (line != 0) {
            int end;
            while ((end = s.buffered.indexOf('\n')) < 0)
                if (!fill(s)) {
                    if (s.buffered.isEmpty())
                        return null;
                    String rest = s.buffered;
                    s.buffered = "";
                    return Core.string(f, rest);
                }
            String text = s.buffered.substring(0, end);
            s.buffered = s.buffered.substring(end + 1);
            return Core.string(f, text.endsWith("\r") ? text.substring(0, end - 1) : text);
        }
        if (limit <= 0)
            throw failure("receive limit must be positive");
        if (s.buffered.isEmpty())
            fill(s);
        int count = (int) Math.min(limit, s.buffered.length());
        String text = s.buffered.substring(0, count);
        s.buffered = s.buffered.substring(count);
        return Core.string(f, text);
    }
    public static void fw_net_timeout(Object socket, double seconds) throws Fail {
        try {
            stream(socket).socket.setSoTimeout(millis(seconds));
        } catch (SocketException e) {
            throw failure("cannot set a timeout: " + why(e));
        }
    }
    public static void fw_net_close(Object o) throws Fail {
        Object r = resource(o);
        if (!(r instanceof Stream || r instanceof Listener || r instanceof Packets))
            throw failure("expected a socket");
        close((AutoCloseable) r);
    }

    // UDP -----------------------------------------------------------------------------------------
    private static final class Packets implements AutoCloseable {
        final DatagramChannel channel;
        InetSocketAddress from, peer, resolved;
        String name = "";
        final ByteBuffer buffer = ByteBuffer.allocate(65536);
        Packets(DatagramChannel channel) {
            this.channel = channel;
        }
        InetSocketAddress address(String host, long port) {
            String wanted = host + "\n" + port;
            if (!wanted.equals(name)) {
                resolved = new InetSocketAddress(resolve(host, port, false)[0], (int) port);
                name = wanted;
            }
            return resolved;
        }
        long send(String data, InetSocketAddress to) {
            if (data.length() > 65507)
                throw failure("a UDP packet holds at most 65507 bytes");
            try {
                return channel.send(ByteBuffer.wrap(Text.raw(data)), to) > 0 || data.isEmpty() ? 1 : 0;
            } catch (java.net.PortUnreachableException e) {
                return 0;
            } catch (IOException e) {
                throw failure("send failed: " + why(e));
            }
        }
        @Override public void close() throws IOException {
            channel.close();
        }
    }
    private static Packets packets(Object o) {
        if (!(resource(o) instanceof Packets))
            throw failure("expected net.udp_socket");
        Packets p = (Packets) resource(o);
        if (!p.channel.isOpen())
            throw failure("socket is closed");
        return p;
    }
    public static Obj fw_net_udp(Frame f, Object host, long port) throws Fail {
        String name = Core.text(host);
        IOException last = null;
        for (InetAddress a : resolve(name, port, true)) {
            DatagramChannel c = null;
            try {
                c = DatagramChannel.open();
                c.setOption(StandardSocketOptions.SO_BROADCAST, true);
                c.configureBlocking(false);
                c.bind(new InetSocketAddress(a, (int) port));
                return Files.resource(f, "net.udp_socket", new Packets(c));
            } catch (IOException e) {
                last = e;
                if (c != null)
                    close(c);
            }
        }
        throw failure("cannot open UDP on " + name + ":" + port + ": " + (last == null ? "no address" : why(last)));
    }
    public static long fw_net_udp_send_to(Object socket, Object data, Object host, long port) throws Fail {
        Packets p = packets(socket);
        return p.send(Core.text(data), p.address(Core.text(host), port));
    }
    public static void fw_net_udp_connect(Object socket, Object host, long port) throws Fail {
        Packets p = packets(socket);
        p.peer = p.address(Core.text(host), port);
    }
    /** 0 send (to the connected peer), 1 reply (to the sender of the last packet received). */
    public static long fw_net_udp_send(Object socket, Object data, long reply) throws Fail {
        Packets p = packets(socket);
        InetSocketAddress to = reply != 0 ? p.from : p.peer;
        if (to == null)
            throw failure(reply != 0 ? "reply needs a packet received first"
                                     : "send needs connect(host, port) first; or use send_to");
        return p.send(Core.text(data), to);
    }
    public static Obj fw_net_udp_receive(Frame f, Object socket) throws Fail {
        Packets p = packets(socket);
        synchronized (p) {
            for (;;)
                try {
                    p.buffer.clear();
                    var from = (InetSocketAddress) p.channel.receive(p.buffer);
                    if (from == null)
                        return null;
                    p.from = from;
                    return Core.string(f, Text.of(p.buffer.array(), 0, p.buffer.position()));
                } catch (java.net.PortUnreachableException e) {
                    // a packet sent earlier bounced
                } catch (IOException e) {
                    throw failure("receive failed: " + why(e));
                }
        }
    }
    public static Obj fw_net_udp_sender(Frame f, Object socket) throws Fail {
        Packets p = packets(socket);
        return Core.string(f, p.from == null ? "" : text(p.from));
    }
    public static long fw_net_udp_wait(Object socket, double seconds) throws Fail {
        Packets p = packets(socket);
        try (Selector s = Selector.open()) {
            p.channel.register(s, SelectionKey.OP_READ);
            long ms = (long) (Math.max(0, seconds) * 1000);
            return (ms > 0 ? s.select(ms) : s.selectNow()) > 0 ? 1 : 0;
        } catch (IOException e) {
            throw failure("cannot wait: " + why(e));
        }
    }
}
