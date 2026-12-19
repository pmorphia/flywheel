package flywheel.runtime;

import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.net.Socket;
import java.nio.file.Files;
import java.nio.file.Path;
import java.security.GeneralSecurityException;
import java.security.KeyFactory;
import java.security.KeyStore;
import java.security.PrivateKey;
import java.security.Signature;
import java.security.cert.Certificate;
import java.security.cert.CertificateFactory;
import java.security.spec.PKCS8EncodedKeySpec;
import java.util.ArrayList;
import java.util.Base64;
import java.util.List;
import java.util.regex.Pattern;
import javax.net.ssl.KeyManagerFactory;
import javax.net.ssl.SSLContext;
import javax.net.ssl.SSLSocket;
import javax.net.ssl.TrustManagerFactory;

/** TLS for HTTPS servers and the HTTP client. */
final class Tls {
    private Tls() {}
    private static final Pattern PEM = Pattern.compile("-----BEGIN ([A-Z0-9 ]+)-----(.*?)-----END \\1-----", Pattern.DOTALL);

    private static List<byte[]> blocks(String text, String kind) {
        var out = new ArrayList<byte[]>();
        for (var m = PEM.matcher(text); m.find();)
            if (m.group(1).equals(kind))
                out.add(Base64.getMimeDecoder().decode(m.group(2)));
        return out;
    }
    private static Certificate[] certificates(Path file) throws IOException, GeneralSecurityException {
        var factory = CertificateFactory.getInstance("X.509");
        var out = new ArrayList<Certificate>();
        for (byte[] der : blocks(Files.readString(file, java.nio.charset.StandardCharsets.ISO_8859_1), "CERTIFICATE"))
            out.add(factory.generateCertificate(new ByteArrayInputStream(der)));
        return out.toArray(new Certificate[0]);
    }
    private static byte[] der(int tag, byte[]... parts) {
        var body = new ByteArrayOutputStream();
        for (byte[] p : parts)
            body.writeBytes(p);
        var out = new ByteArrayOutputStream();
        out.write(tag);
        int n = body.size();
        if (n >= 0x80) {
            int bytes = n < 0x100 ? 1 : n < 0x10000 ? 2 : 3;
            out.write(0x80 | bytes);
            for (int i = bytes - 1; i >= 0; --i)
                out.write(n >> 8 * i);
        } else
            out.write(n);
        out.writeBytes(body.toByteArray());
        return out.toByteArray();
    }
    private static final byte[] ZERO = {2, 1, 0}, RSA = {0x30, 0x0d, 6, 9, 0x2a, (byte) 0x86, 0x48, (byte) 0x86,
        (byte) 0xf7, 0x0d, 1, 1, 1, 5, 0}, EC = {6, 7, 0x2a, (byte) 0x86, 0x48, (byte) 0xce, 0x3d, 2, 1};

    /** Keys in the older RSA and EC forms are wrapped as PKCS #8, which is all Java reads. */
    private static PrivateKey key(Path file) throws IOException, GeneralSecurityException {
        String text = Files.readString(file, java.nio.charset.StandardCharsets.ISO_8859_1);
        for (byte[] k : blocks(text, "PRIVATE KEY"))
            for (String algorithm : new String[] {"RSA", "EC", "EdDSA"})
                try {
                    return KeyFactory.getInstance(algorithm).generatePrivate(new PKCS8EncodedKeySpec(k));
                } catch (GeneralSecurityException e) {
                    // another kind of key
                }
        for (byte[] k : blocks(text, "RSA PRIVATE KEY"))
            return KeyFactory.getInstance("RSA").generatePrivate(
                new PKCS8EncodedKeySpec(der(0x30, ZERO, RSA, der(4, k))));
        for (byte[] k : blocks(text, "EC PRIVATE KEY"))
            // The curve is in the key's optional [0] field: an object identifier.
            for (int i = 0; i + 4 < k.length; ++i)
                if (k[i] == (byte) 0xa0 && k[i + 2] == 6 && k[i + 1] == k[i + 3] + 2) {
                    byte[] curve = java.util.Arrays.copyOfRange(k, i + 2, i + 4 + k[i + 3]);
                    return KeyFactory.getInstance("EC").generatePrivate(
                        new PKCS8EncodedKeySpec(der(0x30, ZERO, der(0x30, EC, curve), der(4, k))));
                }
        throw new GeneralSecurityException("no private key");
    }
    private static boolean pair(Certificate certificate, PrivateKey key) throws GeneralSecurityException {
        String algorithm = key.getAlgorithm().equals("RSA") ? "SHA256withRSA"
            : key.getAlgorithm().startsWith("E") && !key.getAlgorithm().equals("EC") ? "EdDSA" : "SHA256withECDSA";
        Signature s = Signature.getInstance(algorithm);
        s.initSign(key);
        s.update(EC);
        byte[] signed = s.sign();
        s.initVerify(certificate.getPublicKey());
        s.update(EC);
        return s.verify(signed);
    }
    static SSLContext server(String certificate, String key) {
        Certificate[] chain;
        try {
            chain = certificates(flywheel.runtime.Files.path(certificate));
        } catch (IOException | GeneralSecurityException | RuntimeException e) {
            chain = new Certificate[0];
        }
        if (chain.length == 0)
            throw new Fail("cannot load TLS certificate '" + certificate + "'", "FileError");
        PrivateKey secret;
        try {
            secret = key(flywheel.runtime.Files.path(key));
            if (!pair(chain[0], secret))
                throw new GeneralSecurityException("another certificate's key");
        } catch (IOException | GeneralSecurityException | RuntimeException e) {
            throw new Fail("cannot load TLS private key '" + key + "'", "FileError");
        }
        try {
            KeyStore store = KeyStore.getInstance("PKCS12");
            store.load(null, null);
            store.setKeyEntry("key", secret, new char[0], chain);
            var managers = KeyManagerFactory.getInstance(KeyManagerFactory.getDefaultAlgorithm());
            managers.init(store, new char[0]);
            SSLContext context = SSLContext.getInstance("TLS");
            context.init(managers.getKeyManagers(), null, null);
            return context;
        } catch (IOException | GeneralSecurityException e) {
            throw new Fail("cannot create TLS context: " + Text.bytes(String.valueOf(e.getMessage())));
        }
    }

    private static SSLContext client;

    /** Trusts SSL_CERT_FILE or SSL_CERT_DIR when set, otherwise the JVM's certificates. */
    private static synchronized SSLContext client() throws IOException, GeneralSecurityException {
        if (client != null)
            return client;
        var roots = new ArrayList<Certificate>();
        String file = System.getenv("SSL_CERT_FILE"), directory = System.getenv("SSL_CERT_DIR");
        if (file != null && !file.isEmpty() && Files.isReadable(Path.of(file)))
            roots.addAll(List.of(certificates(Path.of(file))));
        if (roots.isEmpty() && directory != null && !directory.isEmpty() && Files.isDirectory(Path.of(directory)))
            for (Path p : flywheel.runtime.Files.entries(Path.of(directory)))
                if (Files.isRegularFile(p))
                    roots.addAll(List.of(certificates(p)));
        if (roots.isEmpty())
            return client = SSLContext.getDefault();
        KeyStore store = KeyStore.getInstance(KeyStore.getDefaultType());
        store.load(null, null);
        for (int i = 0; i < roots.size(); ++i)
            store.setCertificateEntry("root" + i, roots.get(i));
        var trust = TrustManagerFactory.getInstance(TrustManagerFactory.getDefaultAlgorithm());
        trust.init(store);
        SSLContext context = SSLContext.getInstance("TLS");
        context.init(null, trust.getTrustManagers(), null);
        return client = context;
    }
    /** Client handshake over a connected socket, verifying the certificate for `host`. */
    static Socket connect(Socket socket, String host, int port) {
        try {
            SSLSocket s = (SSLSocket) client().getSocketFactory().createSocket(socket, Text.unicode(host), port, true);
            var parameters = s.getSSLParameters();
            parameters.setEndpointIdentificationAlgorithm("HTTPS");
            s.setSSLParameters(parameters);
            s.startHandshake();
            return s;
        } catch (IOException | GeneralSecurityException e) {
            Net.close(socket);
            Throwable why = e;
            while (why.getCause() != null)
                why = why.getCause();
            boolean certificate = why instanceof GeneralSecurityException;
            throw new Fail("TLS handshake with " + host + " failed (" +
                           (certificate ? "certificate verification failed: " : "") +
                           Text.bytes(String.valueOf(why.getMessage())) + ")", "HttpError");
        }
    }
}
