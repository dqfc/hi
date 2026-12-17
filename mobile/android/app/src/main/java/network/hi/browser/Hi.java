package network.hi.browser;

import android.content.Context;
import android.content.SharedPreferences;
import android.net.Uri;
import android.text.TextUtils;

import org.json.JSONArray;
import org.json.JSONObject;

import java.io.BufferedReader;
import java.io.ByteArrayOutputStream;
import java.io.InputStream;
import java.io.InputStreamReader;
import java.net.InetAddress;
import java.net.InetSocketAddress;
import java.net.ServerSocket;
import java.net.Socket;
import java.nio.charset.StandardCharsets;
import java.security.KeyStore;
import java.security.cert.CertificateFactory;
import java.util.Arrays;
import java.util.HashSet;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Locale;
import java.util.Set;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

import javax.net.ssl.SSLContext;
import javax.net.ssl.SSLParameters;
import javax.net.ssl.SSLSocket;
import javax.net.ssl.SSLSocketFactory;
import javax.net.ssl.TrustManagerFactory;

/**
 * The hi network: which names belong to it, and a relay on this device through
 * which the web view reaches the central server over TLS.
 */
final class Hi {
    static final String HOST = "64.181.238.236";
    static final int PORT = 8477;

    private final SharedPreferences prefs;
    private final Set<String> real = new HashSet<>(Arrays.asList("local", "localhost", "onion", "internal",
            "test", "invalid", "example", "home", "corp", "lan", "mail", "arpa", "alt"));
    private final SSLSocketFactory tls;
    private final ServerSocket listener;
    private final ExecutorService threads = Executors.newCachedThreadPool();
    private volatile Set<String> tlds;

    Hi(Context c) throws Exception {
        prefs = c.getSharedPreferences("hi", Context.MODE_PRIVATE);
        try (BufferedReader r = new BufferedReader(new InputStreamReader(c.getAssets().open("iana-tlds.txt")))) {
            for (String l; (l = r.readLine()) != null; ) if (!l.startsWith("#")) real.add(l.trim());
        }
        tlds = clean(Arrays.asList(prefs.getString("tlds", "hi,wd,qqq").split(",")));

        KeyStore ks = KeyStore.getInstance(KeyStore.getDefaultType());
        ks.load(null);
        try (InputStream in = c.getAssets().open("ca.pem")) {
            ks.setCertificateEntry("hi", CertificateFactory.getInstance("X.509").generateCertificate(in));
        }
        TrustManagerFactory tm = TrustManagerFactory.getInstance(TrustManagerFactory.getDefaultAlgorithm());
        tm.init(ks);
        SSLContext ctx = SSLContext.getInstance("TLS");
        ctx.init(null, tm.getTrustManagers(), null);
        tls = ctx.getSocketFactory();

        listener = new ServerSocket(0, 64, InetAddress.getByAddress(new byte[]{127, 0, 0, 1}));
        threads.execute(this::accept);
    }

    int relayPort() {
        return listener.getLocalPort();
    }

    Set<String> tlds() {
        return tlds;
    }

    /** Keeps the well-formed endings that are not endings of the public internet. */
    private Set<String> clean(List<String> in) {
        Set<String> out = new LinkedHashSet<>();
        out.add("hi");
        for (String t : in) {
            t = t.toLowerCase(Locale.ROOT);
            if (t.matches("[a-z][a-z0-9]{0,15}") && !real.contains(t) && out.size() < 200) out.add(t);
        }
        return out;
    }

    boolean isHiHost(String host) {
        if (host == null) return false;
        int dot = host.lastIndexOf('.');
        return dot > 0 && tlds.contains(host.substring(dot + 1).toLowerCase(Locale.ROOT));
    }

    /** Whether a name's ending is unknown, so that it may be a new ending of hi. */
    boolean mayBeHiHost(String host) {
        if (host == null || isHiHost(host)) return false;
        int dot = host.lastIndexOf('.');
        String t = host.substring(dot + 1).toLowerCase(Locale.ROOT);
        return dot > 0 && t.matches("[a-z][a-z0-9]{0,15}") && !real.contains(t);
    }

    /** hi://name/path, as shown to the user, for the http address the web view uses. */
    String show(String url) {
        Uri u = Uri.parse(url);
        return "http".equals(u.getScheme()) && isHiHost(u.getHost()) ? "hi" + url.substring(4) : url;
    }

    /** Fetches the list of endings; true if it changed. Not for the main thread. */
    boolean refresh() {
        try (Socket s = connect()) {
            s.setSoTimeout(15000);
            s.getOutputStream().write(("GET /_hi/tlds HTTP/1.0\r\nHost: " + HOST + "\r\n\r\n").getBytes(StandardCharsets.US_ASCII));
            ByteArrayOutputStream b = new ByteArrayOutputStream();
            byte[] buf = new byte[4096];
            for (int n; b.size() < 65536 && (n = s.getInputStream().read(buf)) > 0; ) b.write(buf, 0, n);
            String t = b.toString("UTF-8");
            if (!t.startsWith("HTTP/1.") || !t.substring(8, 12).equals(" 200")) return false;
            JSONArray a = new JSONObject(t.substring(t.indexOf("\r\n\r\n") + 4)).getJSONArray("tlds");
            String[] l = new String[a.length()];
            for (int i = 0; i < l.length; i++) l[i] = a.getString(i);
            Set<String> now = clean(Arrays.asList(l));
            if (l.length == 0 || now.equals(tlds)) return false;
            tlds = now;
            prefs.edit().putString("tlds", TextUtils.join(",", now)).apply();
            return true;
        } catch (Exception e) {
            return false; // offline: keep the last list
        }
    }

    private SSLSocket connect() throws Exception {
        Socket raw = new Socket();
        try {
            raw.connect(new InetSocketAddress(HOST, PORT), 15000);
            SSLSocket s = (SSLSocket) tls.createSocket(raw, HOST, PORT, true);
            SSLParameters p = s.getSSLParameters();
            p.setEndpointIdentificationAlgorithm("HTTPS"); // the certificate must be for HOST
            s.setSSLParameters(p);
            s.setSoTimeout(15000);
            s.startHandshake();
            s.setSoTimeout(0);
            return s;
        } catch (Exception e) {
            raw.close();
            throw e;
        }
    }

    // ---- relay: bytes in, the same bytes out over TLS ----

    private void accept() {
        while (!listener.isClosed()) {
            try {
                Socket c = listener.accept();
                threads.execute(() -> relay(c));
            } catch (Exception e) {
                try { Thread.sleep(200); } catch (InterruptedException x) { return; }
            }
        }
    }

    private void relay(Socket c) {
        SSLSocket s;
        try {
            s = connect();
        } catch (Exception e) {
            try (Socket x = c) {
                x.getInputStream().read(new byte[8192]);
                x.getOutputStream().write(("HTTP/1.1 502 Bad Gateway\r\nContent-Type: text/html; charset=utf-8\r\nConnection: close\r\n\r\n"
                        + "<title>Not connected</title><body style='font-family:sans-serif;margin:24px'><h3>The hi network cannot be reached</h3>"
                        + "<p>Check your internet connection and reload.</p>").getBytes(StandardCharsets.UTF_8));
            } catch (Exception ignored) {
            }
            return;
        }
        threads.execute(() -> pump(c, s));
        pump(s, c);
    }

    private static void pump(Socket from, Socket to) {
        byte[] b = new byte[16384];
        try {
            InputStream in = from.getInputStream();
            for (int n; (n = in.read(b)) > 0; ) to.getOutputStream().write(b, 0, n);
        } catch (Exception ignored) {
        }
        try { from.close(); } catch (Exception ignored) { }
        try { to.close(); } catch (Exception ignored) { }
    }
}
