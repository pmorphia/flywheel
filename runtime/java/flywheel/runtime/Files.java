package flywheel.runtime;

import java.io.File;
import java.io.IOException;
import java.io.RandomAccessFile;
import java.nio.file.AccessDeniedException;
import java.nio.file.DirectoryNotEmptyException;
import java.nio.file.FileAlreadyExistsException;
import java.nio.file.FileSystemException;
import java.nio.file.InvalidPathException;
import java.nio.file.LinkOption;
import java.nio.file.NoSuchFileException;
import java.nio.file.NotDirectoryException;
import java.nio.file.OpenOption;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.nio.file.StandardOpenOption;
import java.util.ArrayList;
import java.util.Collections;
import java.util.Comparator;
import java.util.List;

/** Files, paths, and the io module. */
public final class Files {
    private Files() {}
    static final boolean WINDOWS = File.separatorChar == '\\';

    static Path path(String text) {
        if (text.indexOf('\0') >= 0)
            throw new Fail("paths cannot contain NUL bytes", "FileError");
        try {
            return Path.of(Text.unicode(text));
        } catch (InvalidPathException e) {
            throw new Fail("invalid path '" + text + "'", "FileError");
        }
    }
    /** A path with forward slashes, as text. */
    static String text(Path p) {
        String s = p.toString();
        return Text.bytes(WINDOWS ? s.replace('\\', '/') : s);
    }
    private static String generic(Object path) {
        String s = Core.text(path);
        if (s.indexOf('\0') >= 0)
            throw new Fail("paths cannot contain NUL bytes", "FileError");
        return WINDOWS ? s.replace('\\', '/') : s;
    }
    static String why(Exception e) {
        if (e instanceof NoSuchFileException || e instanceof java.io.FileNotFoundException)
            return "No such file or directory";
        if (e instanceof AccessDeniedException)
            return "Permission denied";
        if (e instanceof NotDirectoryException)
            return "Not a directory";
        if (e instanceof DirectoryNotEmptyException)
            return "Directory not empty";
        if (e instanceof FileAlreadyExistsException)
            return "File exists";
        if (e instanceof FileSystemException && ((FileSystemException) e).getReason() != null)
            return Text.bytes(((FileSystemException) e).getReason());
        return Text.bytes(String.valueOf(e.getMessage()));
    }
    private static Fail failed(String what, String path, Exception e) {
        return new Fail(what + " '" + path + "': " + why(e), "FileError");
    }

    // Whole files ---------------------------------------------------------------------------------
    static String read(String path) {
        try {
            return Text.of(java.nio.file.Files.readAllBytes(path(path)));
        } catch (IOException e) {
            throw new Fail("cannot read '" + path + "'", "FileError");
        }
    }
    static void write(String path, String data, OpenOption... options) throws IOException {
        java.nio.file.Files.write(path(path), Text.raw(data), options);
    }
    public static long fw_exists(Object path) throws Fail {
        return java.nio.file.Files.exists(path(Core.text(path))) ? 1 : 0;
    }
    public static Obj fw_read(Frame f, Object path) throws Fail {
        return Core.string(f, read(Core.text(path)));
    }
    public static void fw_write(Object path, Object data) throws Fail {
        try {
            write(Core.text(path), Core.text(data));
        } catch (IOException e) {
            throw new Fail("cannot write '" + Core.text(path) + "'", "FileError");
        }
    }
    public static void fw_fs_append(Object path, Object data) throws Fail {
        try {
            write(Core.text(path), Core.text(data), StandardOpenOption.CREATE, StandardOpenOption.APPEND);
        } catch (IOException e) {
            throw new Fail("cannot append to file '" + generic(path) + "'", "FileError");
        }
    }
    public static void fw_remove(Object path) throws Fail {
        try {
            java.nio.file.Files.deleteIfExists(path(Core.text(path)));
        } catch (IOException e) {
            throw new Fail("file operation failed: " + why(e), "FileError");
        }
    }
    public static Obj fw_try_read(Frame f, Object path) throws Fail {
        Node out = Core.node(f, Obj.RESULT);
        boolean ok = true;
        Obj value;
        try {
            value = fw_read(f, path);
        } catch (Fail e) {
            if (!e.type.equals("FileError"))
                throw e;
            ok = false;
            var error = Core.own(f, new Node.Rare(Obj.ERROR));
            error.text = e.text;
            error.errorType = e.type;
            value = error;
        }
        out.slots.add(Slot.of(ok));
        out.slots.add(Slot.of(value));
        return out;
    }

    // Directories ---------------------------------------------------------------------------------
    private static boolean directory(Path p) {
        return java.nio.file.Files.isDirectory(p);
    }
    private static boolean realDirectory(Path p) {
        return java.nio.file.Files.isDirectory(p, LinkOption.NOFOLLOW_LINKS);
    }
    static List<Path> entries(Path p) throws IOException {
        var out = new ArrayList<Path>();
        try (var all = java.nio.file.Files.newDirectoryStream(p)) {
            for (Path e : all)
                out.add(e);
        }
        return out;
    }
    private static void walk(Path root, Path at, List<String> out) throws IOException {
        for (Path e : entries(at)) {
            out.add(text(root.relativize(e)));
            if (realDirectory(e))
                walk(root, e, out);
        }
    }
    /** Sorted names, or every relative path below the directory. */
    public static Obj fw_fs_list(Frame f, Object path, long recursive) throws Fail {
        Path root = path(Core.text(path));
        var names = new ArrayList<String>();
        try {
            if (recursive != 0)
                walk(root, root, names);
            else
                for (Path e : entries(root))
                    names.add(text(e.getFileName()));
        } catch (IOException e) {
            throw failed("cannot list directory", generic(path), e);
        }
        Collections.sort(names);
        return Strings.array(f, names);
    }
    public static void fw_fs_mkdir(Object path) throws Fail {
        try {
            java.nio.file.Files.createDirectories(path(Core.text(path)));
        } catch (IOException e) {
            throw failed("cannot create directory", generic(path), e);
        }
    }
    /** 0 is_dir, 1 is_file, 2 size. */
    public static long fw_fs_query(Object path, long operation) throws Fail {
        Path p = path(Core.text(path));
        if (operation == 0)
            return directory(p) ? 1 : 0;
        if (operation == 1)
            return java.nio.file.Files.isRegularFile(p) ? 1 : 0;
        try {
            if (directory(p))
                throw new FileSystemException(p.toString(), null, "Is a directory");
            return java.nio.file.Files.size(p);
        } catch (IOException e) {
            throw failed("cannot read size of", generic(path), e);
        }
    }
    private static void copy(Path from, Path to) throws IOException {
        if (directory(from)) {
            if (!directory(to))
                java.nio.file.Files.createDirectory(to);
            for (Path e : entries(from))
                copy(e, to.resolve(e.getFileName()));
        } else
            java.nio.file.Files.copy(from, directory(to) ? to.resolve(from.getFileName()) : to,
                                     StandardCopyOption.REPLACE_EXISTING);
    }
    /** 0 copy (recursive, overwriting), 1 rename or move. */
    public static void fw_fs_copy(Object from, Object to, long operation) throws Fail {
        Path source = path(Core.text(from)), target = path(Core.text(to));
        try {
            if (operation == 1)
                java.nio.file.Files.move(source, target, StandardCopyOption.REPLACE_EXISTING);
            else
                copy(source, target);
        } catch (IOException e) {
            throw failed(operation == 1 ? "cannot move" : "cannot copy", generic(from), e);
        }
    }
    static long removeAll(Path p) throws IOException {
        long n = 0;
        if (realDirectory(p))
            for (Path e : entries(p))
                n += removeAll(e);
        return n + (java.nio.file.Files.deleteIfExists(p) ? 1 : 0);
    }
    public static long fw_fs_remove_all(Object path) throws Fail {
        try {
            return removeAll(path(Core.text(path)));
        } catch (IOException e) {
            throw failed("cannot remove", generic(path), e);
        }
    }

    // Paths as text, with the rules of C++'s std::filesystem::path --------------------------------
    /** Where the part after a root such as / or C:/ starts. */
    private static int root(String p) {
        int at = WINDOWS && p.length() >= 2 && p.charAt(1) == ':' ? 2 : 0;
        while (at < p.length() && p.charAt(at) == '/')
            ++at;
        return at;
    }
    private static boolean absolute(String p) {
        return WINDOWS ? p.length() > 2 && p.charAt(1) == ':' && p.charAt(2) == '/' : p.startsWith("/");
    }
    static String filename(String p) {
        return p.substring(Math.max(root(p), p.lastIndexOf('/') + 1));
    }
    static String parent(String p) {
        int root = root(p), end = Math.max(root, p.lastIndexOf('/') + 1);
        while (end > root && p.charAt(end - 1) == '/')
            --end;
        return p.substring(0, end);
    }
    static String extension(String p) {
        String name = filename(p);
        int dot = name.lastIndexOf('.');
        return dot <= 0 || name.equals("..") ? "" : name.substring(dot);
    }
    static String normal(String p) {
        if (p.isEmpty())
            return p;
        int root = root(p);
        String head = p.substring(0, root);
        if (head.endsWith("//"))
            head = head.substring(0, head.indexOf('/') + 1);
        var parts = new ArrayList<String>();
        boolean slash = false;
        for (String part : p.substring(root).split("/", -1)) {
            slash = part.isEmpty() || part.equals(".") || part.equals("..");
            if (part.isEmpty() || part.equals("."))
                continue;
            if (part.equals("..") && !parts.isEmpty() && !parts.get(parts.size() - 1).equals(".."))
                parts.remove(parts.size() - 1);
            else if (!part.equals("..") || !head.endsWith("/"))
                parts.add(part);
        }
        String out = head + String.join("/", parts);
        if (out.isEmpty())
            return ".";
        return slash && !parts.isEmpty() && !parts.get(parts.size() - 1).equals("..") ? out + "/" : out;
    }
    static String join(String a, String b) {
        if (absolute(b) || a.isEmpty())
            return b;
        return a.endsWith("/") ? a + b : a + "/" + b;
    }
    static String cwd() {
        return text(Path.of("").toAbsolutePath());
    }
    /** 0 basename, 1 dirname, 2 extension, 3 stem, 4 absolute, 5 normalize. */
    public static Obj fw_fs_path(Frame f, Object path, long operation) throws Fail {
        String p = generic(path);
        switch ((int) operation) {
        case 0:
            return Core.string(f, filename(p));
        case 1:
            return Core.string(f, parent(p));
        case 2:
            return Core.string(f, extension(p));
        case 3: {
            String name = filename(p);
            return Core.string(f, name.substring(0, name.length() - extension(p).length()));
        }
        case 4:
            return Core.string(f, normal(absolute(p) ? p : join(cwd(), p)));
        default:
            return Core.string(f, normal(p));
        }
    }
    public static Obj fw_fs_join(Frame f, Object parts) throws Fail {
        String out = "";
        for (Slot s : Core.items(parts))
            out = join(out, generic(s.o));
        return Core.string(f, out);
    }
    /** 0 current directory, 1 temporary directory. */
    public static Obj fw_fs_location(Frame f, long which) throws Fail {
        if (which == 0)
            return Core.string(f, cwd());
        String chosen = System.getenv("TMPDIR");
        return Core.string(f, text(Path.of(chosen != null && !WINDOWS ? chosen : System.getProperty("java.io.tmpdir"))));
    }

    // io ------------------------------------------------------------------------------------------
    private static final java.io.BufferedInputStream in = new java.io.BufferedInputStream(System.in);

    /** A line without its end, or null at the end of input. */
    static String line() {
        try {
            synchronized (in) {
                StringBuilder out = new StringBuilder();
                for (int c; (c = in.read()) != '\n'; out.append((char) c))
                    if (c < 0) {
                        if (out.length() == 0)
                            return null;
                        break;
                    }
                if (out.length() > 0 && out.charAt(out.length() - 1) == '\r')
                    out.setLength(out.length() - 1);
                return out.toString();
            }
        } catch (IOException e) {
            return null;
        }
    }
    public static Obj fw_input(Frame f, Object prompt) throws Fail {
        Out.write(Core.text(prompt), false);
        Out.flush();
        String line = line();
        if (line == null)
            throw new Fail("end of input", "InputError");
        return Core.string(f, line);
    }
    public static void fw_io_write(Object text, long error) throws Fail {
        if (error != 0)
            Out.error(Core.text(text));
        else
            Out.write(Core.text(text), false);
    }
    public static void fw_io_flush() {
        Out.flush();
    }
    public static Obj fw_io_read_line(Frame f) {
        Out.flush();
        String line = line();
        return line == null ? null : Core.string(f, line);
    }
    public static Obj fw_io_read_all(Frame f) throws Fail {
        Out.flush();
        try {
            synchronized (in) {
                return Core.string(f, Text.of(in.readAllBytes()));
            }
        } catch (IOException e) {
            return Core.string(f, "");
        }
    }
    /** An open io.file: one position for reading and writing, with a buffer for each. */
    private static final class Stream implements AutoCloseable {
        final String path;
        final RandomAccessFile file;
        final boolean append;
        private final byte[] ahead = new byte[8192];
        private int at, end;
        private final byte[] behind = new byte[8192];
        private int waiting;
        boolean closed;

        Stream(String path, String mode) throws IOException {
            this.path = path;
            append = mode.equals("a");
            File f = path(path).toFile();
            if (f.isDirectory() || ((mode.equals("r") || mode.equals("r+")) && !f.exists()))
                throw new NoSuchFileException(path);
            file = new RandomAccessFile(f, mode.equals("r") ? "r" : "rw");
            if (mode.equals("w"))
                file.setLength(0);
        }
        int read() throws IOException {
            if (at == end) {
                flush();
                at = 0;
                end = Math.max(0, file.read(ahead));
                if (end == 0)
                    return -1;
            }
            return ahead[at++] & 0xff;
        }
        void write(String text) throws IOException {
            if (at != end) {
                file.seek(file.getFilePointer() - (end - at));
                at = end = 0;
            }
            for (int i = 0; i < text.length(); ++i) {
                if (waiting == behind.length)
                    flush();
                behind[waiting++] = (byte) text.charAt(i);
            }
        }
        void flush() throws IOException {
            if (waiting > 0) {
                if (append)
                    file.seek(file.length());
                file.write(behind, 0, waiting);
                waiting = 0;
            }
        }
        @Override public void close() throws IOException {
            if (!closed) {
                closed = true;
                try {
                    flush();
                } finally {
                    file.close();
                }
            }
        }
    }
    private static Stream stream(Object o) {
        if (!(o instanceof Node.Rare) || !(((Node.Rare) o).resource instanceof Stream))
            throw new Fail("expected io.file", "FileError");
        Stream s = (Stream) ((Node.Rare) o).resource;
        if (s.closed)
            throw new Fail("file '" + s.path + "' is closed", "FileError");
        return s;
    }
    static Obj resource(Frame f, String type, AutoCloseable what) {
        var out = Core.own(f, new Node.Rare(Obj.RESOURCE));
        out.text = type;
        out.resource = what;
        return out;
    }
    public static Obj fw_io_open(Frame f, Object path, Object mode) throws Fail {
        String m = Core.text(mode), p = generic(path);
        if (!List.of("r", "w", "a", "r+").contains(m))
            throw new Fail("file mode must be \"r\", \"w\", \"a\", or \"r+\"", "FileError");
        try {
            return resource(f, "io.file", new Stream(p, m));
        } catch (IOException e) {
            throw new Fail("cannot open file '" + p + "'", "FileError");
        }
    }
    private static String line(Stream s) throws IOException {
        StringBuilder out = new StringBuilder();
        for (int c; (c = s.read()) != '\n'; out.append((char) c))
            if (c < 0) {
                if (out.length() == 0)
                    return null;
                break;
            }
        if (out.length() > 0 && out.charAt(out.length() - 1) == '\r')
            out.setLength(out.length() - 1);
        return out.toString();
    }
    /** 0 read_line (null at the end), 1 read_all, 2 lines. */
    public static Obj fw_io_file_read(Frame f, Object file, long operation) throws Fail {
        Stream s = stream(file);
        synchronized (s) {
            try {
                if (operation == 1) {
                    StringBuilder out = new StringBuilder();
                    for (int c; (c = s.read()) >= 0;)
                        out.append((char) c);
                    return Core.string(f, out);
                }
                String line = line(s);
                if (operation == 0)
                    return line == null ? null : Core.string(f, line);
                var lines = new ArrayList<String>();
                for (; line != null; line = line(s))
                    lines.add(line);
                return Strings.array(f, lines);
            } catch (IOException e) {
                throw new Fail("cannot read file '" + s.path + "'", "FileError");
            }
        }
    }
    public static void fw_io_file_write(Object file, Object text) throws Fail {
        Stream s = stream(file);
        synchronized (s) {
            try {
                s.write(Core.text(text));
            } catch (IOException e) {
                throw new Fail("cannot write to file '" + s.path + "'", "FileError");
            }
        }
    }
    public static void fw_io_file_close(Object file) throws Fail {
        Stream s = stream(file);
        synchronized (s) {
            try {
                s.close();
            } catch (IOException e) {
                throw new Fail("cannot write to file '" + s.path + "'", "FileError");
            }
        }
    }
    static final Comparator<Path> BY_NAME = Comparator.comparing(Files::text);
}
