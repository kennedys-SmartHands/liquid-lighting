package com.liquidlighting.app;

import android.app.Activity;
import android.content.Intent;
import android.graphics.Color;
import android.media.AudioFormat;
import android.media.AudioRecord;
import android.media.MediaRecorder;
import android.media.audiofx.Visualizer;
import android.net.Uri;
import android.os.Bundle;
import android.view.Window;
import android.content.pm.PackageManager;
import android.webkit.JavascriptInterface;
import android.webkit.PermissionRequest;
import android.webkit.ValueCallback;
import android.webkit.WebChromeClient;
import android.webkit.WebResourceRequest;
import android.webkit.WebSettings;
import android.webkit.WebView;
import android.webkit.WebViewClient;

import java.io.BufferedReader;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.net.Inet4Address;
import java.net.InetAddress;
import java.net.NetworkInterface;
import java.net.ServerSocket;
import java.net.Socket;
import java.net.DatagramPacket;
import java.net.DatagramSocket;
import java.net.InetAddress;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.util.Collections;

/**
 * Liquid Lighting — native wrapper + WiFi share server.
 * "Share on this WiFi" (Setup tab) runs a tiny HTTP server on port 8765 that
 * serves a landing page, the web app itself, and this APK — so a friend on the
 * same network can try it or install it straight from this phone.
 */
public class MainActivity extends Activity {
    private WebView web;
    private ServerSocket server;
    private final java.util.concurrent.atomic.AtomicInteger shareConns = new java.util.concurrent.atomic.AtomicInteger();
    private ValueCallback<Uri[]> filePathCallback;  // room-photo picker
    private volatile boolean micOn = false;         // native mic level streamer
    private Visualizer vis;                         // phone-audio (media) capture
    private String pendingAction;                   // from widget / intents
    // WLED audio sync (UDP 239.0.0.1:11988, packet format "00002")
    private volatile boolean audioSync = false;
    private volatile float audioGain = 1f;
    private volatile InetAddress[] syncTargets = new InetAddress[0];  // unicast to each controller too
    private static final double[] PINK = {1.70,1.71,1.73,1.78,1.68,1.56,1.55,1.63,1.79,1.62,1.80,2.06,2.47,3.35,6.83,9.55};
    private double bassAvg = 0;
    private DatagramSocket udp;
    private int frameCounter = 0;
    private long lastSyncSend = 0;
    private double volSmth = 0, volAvg = 0.02;
    private static final double[] BAND_HZ = {43,86,129,216,301,430,560,818,1120,1421,1895,2412,3015,3704,4479,7106,9259};

    private static void fft(double[] re, double[] im) {
        int n = re.length;
        for (int i = 1, j = 0; i < n; i++) {
            int bit = n >> 1;
            for (; (j & bit) != 0; bit >>= 1) j ^= bit;
            j ^= bit;
            if (i < j) { double t = re[i]; re[i] = re[j]; re[j] = t; t = im[i]; im[i] = im[j]; im[j] = t; }
        }
        for (int len = 2; len <= n; len <<= 1) {
            double ang = -2 * Math.PI / len, wr = Math.cos(ang), wi = Math.sin(ang);
            for (int i = 0; i < n; i += len) {
                double cr = 1, ci = 0;
                for (int j = 0; j < len / 2; j++) {
                    int a = i + j, b = i + j + len / 2;
                    double xr = re[b] * cr - im[b] * ci, xi = re[b] * ci + im[b] * cr;
                    re[b] = re[a] - xr; im[b] = im[a] - xi; re[a] += xr; im[a] += xi;
                    double t = cr * wr - ci * wi; ci = cr * wi + ci * wr; cr = t;
                }
            }
        }
    }

    /** samples normalized -1..1; builds a WLED v2 audio-sync packet and multicasts it. */
    private void audioSyncProcess(double[] samples, int sampleRate, double rms) {
        if (!audioSync) return;
        long now = System.currentTimeMillis();
        if (now - lastSyncSend < 40) return;
        lastSyncSend = now;
        final int N = 512;
        double[] re = new double[N], im = new double[N];
        for (int i = 0; i < N; i++) {
            double w = 0.5 - 0.5 * Math.cos(2 * Math.PI * i / (N - 1)); // Hann
            re[i] = (i < samples.length ? samples[i] : 0) * w;
        }
        fft(re, im);
        double binHz = (double) sampleRate / N;
        int[] bands = new int[16];
        double maxMag = 0; int maxBin = 1;
        boolean gateOpen = rms > 0.004; // noise gate
        for (int b = 0; b < 16; b++) {
            int k0 = Math.max(1, (int) Math.floor(BAND_HZ[b] / binHz)), k1 = Math.max(k0, (int) Math.floor(BAND_HZ[b + 1] / binHz));
            double sum = 0; int cnt = 0;
            for (int k = k0; k <= k1 && k < N / 2; k++) {
                double m = Math.hypot(re[k], im[k]) / (N / 4.0); // normalize: full-scale tone ≈ 1.0
                sum += m; cnt++;
                if (m > maxMag) { maxMag = m; maxBin = k; }
            }
            double avg = cnt > 0 ? sum / cnt : 0;
            // WLED-style: pink-noise equalization then square-root curve into 0..255
            double lvl = gateOpen ? avg * PINK[b] * audioGain * 6.0 : 0;
            bands[b] = (int) Math.round(255.0 * Math.sqrt(Math.max(0, Math.min(1, lvl))));
        }
        double vol = gateOpen ? 255.0 * Math.sqrt(Math.min(1, rms * audioGain * 2.5)) : 0;
        volSmth = volSmth * 0.6 + vol * 0.4;
        volAvg = volAvg * 0.95 + vol * 0.05;
        double bass = (bands[0] + bands[1] + bands[2]) / 3.0;
        int peak = (bass > Math.max(40, bassAvg * 1.6)) ? 1 : 0;
        bassAvg = bassAvg * 0.9 + bass * 0.1;

        ByteBuffer bb = ByteBuffer.allocate(44).order(ByteOrder.LITTLE_ENDIAN);
        bb.put(new byte[]{'0','0','0','0','2',0});   // header "00002"
        bb.put((byte) 0).put((byte) 0);              // pressure (unused)
        bb.putFloat((float) vol);                    // sampleRaw
        bb.putFloat((float) volSmth);                // sampleSmth
        bb.put((byte) peak);                         // samplePeak
        bb.put((byte) (frameCounter++ & 0xff));      // frameCounter
        for (int b = 0; b < 16; b++) bb.put((byte) bands[b]);
        bb.putShort((short) 0);                      // zeroCrossingCount
        bb.putFloat((float) Math.min(255, 255.0 * Math.sqrt(Math.min(1, maxMag * audioGain * 6.0)))); // FFT_Magnitude
        bb.putFloat((float) (maxBin * binHz));       // FFT_MajorPeak (Hz)
        try {
            if (udp == null) udp = new DatagramSocket();
            byte[] data = bb.array();
            udp.send(new DatagramPacket(data, data.length, InetAddress.getByName("239.0.0.1"), 11988)); // multicast (WLED default)
            for (InetAddress a : syncTargets)                                                             // + direct, for routers that drop multicast
                udp.send(new DatagramPacket(data, data.length, a, 11988));
        } catch (Exception ignored) {}
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        requestWindowFeature(Window.FEATURE_NO_TITLE);

        web = new WebView(this);
        web.setBackgroundColor(Color.parseColor("#0a1a24"));

        WebSettings s = web.getSettings();
        s.setJavaScriptEnabled(true);
        s.setDomStorageEnabled(true);
        s.setAllowFileAccess(false);                 // file:///android_asset still loads
        s.setAllowFileAccessFromFileURLs(false);
        s.setAllowUniversalAccessFromFileURLs(false);
        s.setAllowContentAccess(false);
        s.setMixedContentMode(WebSettings.MIXED_CONTENT_ALWAYS_ALLOW);
        s.setSupportZoom(false);

        pendingAction = getIntent() != null ? getIntent().getStringExtra("ll_action") : null;
        web.setWebViewClient(new WebViewClient() {
            @Override
            public boolean shouldOverrideUrlLoading(WebView view, WebResourceRequest request) {
                // Only our own bundled page may live in this WebView (it holds the native bridge).
                // Anything else opens in the user's browser.
                Uri u = request.getUrl();
                if ("file".equals(u.getScheme()) && u.getPath() != null && u.getPath().startsWith("/android_asset/")) return false;
                String sc = u.getScheme();
                if ("http".equals(sc) || "https".equals(sc)) {
                    try { startActivity(new Intent(Intent.ACTION_VIEW, u)); } catch (Exception ignored) {}
                }
                return true;
            }
            @Override
            public void onPageFinished(WebView view, String url) {
                deliverPendingAction();
            }
        });
        web.setWebChromeClient(new WebChromeClient() {
            @Override
            public void onPermissionRequest(final PermissionRequest request) {
                runOnUiThread(new Runnable() {
                    @Override public void run() {
                        if (checkSelfPermission(android.Manifest.permission.RECORD_AUDIO)
                                == PackageManager.PERMISSION_GRANTED) {
                            request.grant(request.getResources());
                        } else {
                            requestPermissions(new String[]{android.Manifest.permission.RECORD_AUDIO}, 7);
                            request.deny(); // user taps Start again after granting
                        }
                    }
                });
            }

            @Override
            public boolean onShowFileChooser(WebView wv, ValueCallback<Uri[]> callback,
                                             FileChooserParams params) {
                if (filePathCallback != null) filePathCallback.onReceiveValue(null);
                filePathCallback = callback;
                try {
                    startActivityForResult(params.createIntent(), 9);
                } catch (Exception e) {
                    filePathCallback = null;
                    return false;
                }
                return true;
            }
        });
        web.addJavascriptInterface(new Bridge(), "LLNative");

        setContentView(web);
        web.loadUrl("file:///android_asset/liquid-lighting.html");
    }

    private void deliverPendingAction() {
        if (pendingAction == null || web == null) return;
        final String a = pendingAction; pendingAction = null;
        web.postDelayed(new Runnable() {
            @Override public void run() {
                web.evaluateJavascript("window.__nativeAction&&window.__nativeAction(" + org.json.JSONObject.quote(a) + ")", null);
            }
        }, 900);
    }

    @Override
    protected void onNewIntent(Intent intent) {
        super.onNewIntent(intent);
        setIntent(intent);
        pendingAction = intent.getStringExtra("ll_action");
        deliverPendingAction();
    }

    @Override
    public void onRequestPermissionsResult(int code, String[] perms, int[] results) {
        if (code == 7 && results.length > 0
                && results[0] == PackageManager.PERMISSION_GRANTED) {
            web.evaluateJavascript("window.__micGranted&&window.__micGranted()", null);
        }
    }

    @Override
    protected void onActivityResult(int requestCode, int resultCode, Intent data) {
        if (requestCode == 9 && filePathCallback != null) {
            filePathCallback.onReceiveValue(
                WebChromeClient.FileChooserParams.parseResult(resultCode, data));
            filePathCallback = null;
        } else {
            super.onActivityResult(requestCode, resultCode, data);
        }
    }

    @Override
    public void onBackPressed() {
        if (web != null && web.canGoBack()) web.goBack();
        else super.onBackPressed();
    }

    @Override
    protected void onDestroy() {
        micOn = false;
        try { if (vis != null) { vis.setEnabled(false); vis.release(); } } catch (Exception ignored) {}
        stopServer();
        if (web != null) web.destroy();
        super.onDestroy();
    }

    // ---------- share server ----------

    private String deviceIp() {
        try {
            for (NetworkInterface ni : Collections.list(NetworkInterface.getNetworkInterfaces())) {
                for (InetAddress a : Collections.list(ni.getInetAddresses())) {
                    if (a instanceof Inet4Address && a.isSiteLocalAddress()) return a.getHostAddress();
                }
            }
        } catch (Exception ignored) {}
        return null;
    }

    private void stopServer() {
        try { if (server != null) server.close(); } catch (Exception ignored) {}
        server = null;
    }

    private byte[] readAppHtml() throws IOException {
        InputStream in = getAssets().open("liquid-lighting.html");
        ByteArrayOutputStream bo = new ByteArrayOutputStream();
        byte[] buf = new byte[8192];
        int n;
        while ((n = in.read(buf)) > 0) bo.write(buf, 0, n);
        in.close();
        return bo.toByteArray();
    }

    private static final String LANDING =
        "<!doctype html><html><head><meta name=viewport content='width=device-width,initial-scale=1'>" +
        "<title>Liquid Lighting</title><style>" +
        "body{background:#0a1a24;color:#e6ede5;font-family:sans-serif;display:flex;flex-direction:column;" +
        "align-items:center;justify-content:center;min-height:95vh;gap:18px;text-align:center;padding:20px}" +
        "a{display:block;background:#86b1ac;color:#fff;text-decoration:none;padding:16px 26px;border-radius:14px;" +
        "font-size:18px;min-width:240px}a.alt{background:#173c4a;border:1px solid #2a5563}" +
        "p{color:#8c94b8;max-width:340px;line-height:1.5}h1{letter-spacing:.08em}" +
        "</style></head><body><h1>LIQUID LIGHTING</h1>" +
        "<a href='/app'>Open in this browser</a>" +
        "<a class='alt' href='/apk'>Download the Android app</a>" +
        "<p>Shared over local WiFi from a friend's phone. The browser version works immediately; " +
        "the APK installs the full app (allow installs from this browser when Android asks).</p></body></html>";

    private void handle(Socket sock) {
        try {
            BufferedReader br = new BufferedReader(new InputStreamReader(sock.getInputStream()));
            String line = br.readLine();
            if (line == null) { sock.close(); return; }
            String[] parts = line.split(" ");
            String path = parts.length > 1 ? parts[1] : "/";
            String h;
            while ((h = br.readLine()) != null && !h.isEmpty()) { /* drain headers */ }

            OutputStream out = sock.getOutputStream();
            if (path.startsWith("/apk")) {
                File f = new File(getApplicationInfo().sourceDir); // serve our own APK
                out.write(("HTTP/1.1 200 OK\r\n" +
                        "Content-Type: application/vnd.android.package-archive\r\n" +
                        "Content-Disposition: attachment; filename=\"LiquidLighting.apk\"\r\n" +
                        "Content-Length: " + f.length() + "\r\nConnection: close\r\n\r\n")
                        .getBytes(StandardCharsets.UTF_8));
                FileInputStream fi = new FileInputStream(f);
                byte[] buf = new byte[16384];
                int n;
                while ((n = fi.read(buf)) > 0) out.write(buf, 0, n);
                fi.close();
            } else if (path.startsWith("/app")) {
                byte[] body = readAppHtml();
                out.write(("HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\n" +
                        "Content-Length: " + body.length + "\r\nConnection: close\r\n\r\n")
                        .getBytes(StandardCharsets.UTF_8));
                out.write(body);
            } else {
                byte[] body = LANDING.getBytes(StandardCharsets.UTF_8);
                out.write(("HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\n" +
                        "Content-Length: " + body.length + "\r\nConnection: close\r\n\r\n")
                        .getBytes(StandardCharsets.UTF_8));
                out.write(body);
            }
            out.flush();
            sock.close();
        } catch (Exception e) {
            try { sock.close(); } catch (Exception ignored) {}
        }
    }

    private class Bridge {
        @JavascriptInterface
        public String startShare() {
            final String ip = deviceIp();
            if (ip == null) return "";
            if (server == null || server.isClosed()) {
                try {
                    server = new ServerSocket(8765);
                } catch (Exception e) {
                    return "";
                }
                Thread t = new Thread(new Runnable() {
                    @Override public void run() {
                        while (server != null && !server.isClosed()) {
                            try {
                                final Socket c = server.accept();
                                if (shareConns.incrementAndGet() > 6) { shareConns.decrementAndGet(); try { c.close(); } catch (Exception ignored) {} continue; }
                                new Thread(new Runnable() {
                                    @Override public void run() {
                                        try { c.setSoTimeout(5000); handle(c); } catch (Exception ignored) {}
                                        finally { shareConns.decrementAndGet(); }
                                    }
                                }).start();
                            } catch (Exception e) { break; }
                        }
                    }
                });
                t.setDaemon(true);
                t.start();
            }
            return "http://" + ip + ":8765";
        }

        @JavascriptInterface
        public String shareUrl() {
            String ip = deviceIp();
            return (server != null && !server.isClosed() && ip != null) ? "http://" + ip + ":8765" : "";
        }

        @JavascriptInterface
        public void stopShare() { stopServer(); }

        @JavascriptInterface
        public void requestMic() { micStart(); }

        // Captures mic natively and streams RMS level into JS (~10 Hz) via __micLevel().
        // WebView getUserMedia is unusable from file:// (null origin), so we bypass it.
        @JavascriptInterface
        public String micStart() {
            if (checkSelfPermission(android.Manifest.permission.RECORD_AUDIO)
                    != PackageManager.PERMISSION_GRANTED) {
                requestPermissions(new String[]{android.Manifest.permission.RECORD_AUDIO}, 7);
                return "perm";
            }
            if (micOn) return "ok";
            micOn = true;
            Thread t = new Thread(new Runnable() {
                @Override public void run() {
                    int min = AudioRecord.getMinBufferSize(22050,
                            AudioFormat.CHANNEL_IN_MONO, AudioFormat.ENCODING_PCM_16BIT);
                    AudioRecord rec = null;
                    try {
                        rec = new AudioRecord(MediaRecorder.AudioSource.MIC, 22050,
                                AudioFormat.CHANNEL_IN_MONO, AudioFormat.ENCODING_PCM_16BIT,
                                Math.max(min, 4096));
                        rec.startRecording();
                        short[] buf = new short[2048];
                        long last = 0;
                        while (micOn) {
                            int n = rec.read(buf, 0, buf.length);
                            if (n <= 0) continue;
                            double sum = 0;
                            for (int i = 0; i < n; i++) { double s = buf[i] / 32768.0; sum += s * s; }
                            final double rms = Math.sqrt(sum / n);
                            if (audioSync) {
                                double[] s = new double[Math.min(n, 512)];
                                for (int i = 0; i < s.length; i++) s[i] = buf[i] / 32768.0;
                                audioSyncProcess(s, 22050, rms);
                            }
                            long now = System.currentTimeMillis();
                            if (now - last > 90) {
                                last = now;
                                runOnUiThread(new Runnable() {
                                    @Override public void run() {
                                        web.evaluateJavascript("window.__micLevel&&window.__micLevel("
                                                + String.format(java.util.Locale.US, "%.4f", rms) + ")", null);
                                    }
                                });
                            }
                        }
                    } catch (Exception e) {
                        micOn = false;
                    } finally {
                        try { if (rec != null) { rec.stop(); rec.release(); } } catch (Exception ignored) {}
                    }
                }
            });
            t.setDaemon(true);
            t.start();
            return "ok";
        }

        @JavascriptInterface
        public void micStop() { micOn = false; }

        @JavascriptInterface
        public void syncState(String json) {
            NativeActions.saveState(MainActivity.this, json);
            LiquidWidget.refreshAll(MainActivity.this);
        }

        // Phone-audio sync: taps the device's output mix via the Visualizer API.
        @JavascriptInterface
        public String mediaStart() {
            if (checkSelfPermission(android.Manifest.permission.RECORD_AUDIO)
                    != PackageManager.PERMISSION_GRANTED) {
                requestPermissions(new String[]{android.Manifest.permission.RECORD_AUDIO}, 7);
                return "perm";
            }
            try {
                mediaStop();
                vis = new Visualizer(0); // session 0 = global output mix
                vis.setCaptureSize(Visualizer.getCaptureSizeRange()[1]);
                vis.setDataCaptureListener(new Visualizer.OnDataCaptureListener() {
                    @Override public void onWaveFormDataCapture(Visualizer v, byte[] wf, int rate) {
                        double sum = 0;
                        for (byte b : wf) { double s = ((b & 0xff) - 128) / 128.0; sum += s * s; }
                        final double rms = Math.sqrt(sum / wf.length);
                        if (audioSync) {
                            double[] s = new double[Math.min(wf.length, 512)];
                            for (int i = 0; i < s.length; i++) s[i] = ((wf[i] & 0xff) - 128) / 128.0;
                            audioSyncProcess(s, Math.max(8000, rate / 1000), rms); // rate arrives in mHz
                        }
                        runOnUiThread(new Runnable() {
                            @Override public void run() {
                                web.evaluateJavascript("window.__micLevel&&window.__micLevel("
                                        + String.format(java.util.Locale.US, "%.4f", rms) + ")", null);
                            }
                        });
                    }
                    @Override public void onFftDataCapture(Visualizer v, byte[] fft, int rate) {}
                }, Math.min(Visualizer.getMaxCaptureRate(), 12000), true, false);
                vis.setEnabled(true);
                return "ok";
            } catch (Exception e) {
                mediaStop();
                return "fail";
            }
        }

        @JavascriptInterface
        public void setAudioSync(final boolean on, float gain, final String hostsJson) {
            audioSync = on; audioGain = Math.max(0.2f, Math.min(5f, gain));
            if (!on && udp != null) { try { udp.close(); } catch (Exception ignored) {} udp = null; }
            new Thread(new Runnable() { // DNS/host resolution off the UI thread
                @Override public void run() {
                    java.util.ArrayList<InetAddress> list = new java.util.ArrayList<InetAddress>();
                    try {
                        org.json.JSONArray arr = new org.json.JSONArray(hostsJson == null ? "[]" : hostsJson);
                        for (int i = 0; i < arr.length(); i++) {
                            try { list.add(InetAddress.getByName(arr.getString(i))); } catch (Exception ignored) {}
                        }
                    } catch (Exception ignored) {}
                    syncTargets = list.toArray(new InetAddress[0]);
                }
            }).start();
        }

        @JavascriptInterface
        public void mediaStop() {
            try { if (vis != null) { vis.setEnabled(false); vis.release(); } } catch (Exception ignored) {}
            vis = null;
        }

        @JavascriptInterface
        public void systemShare(String text) {
            Intent i = new Intent(Intent.ACTION_SEND);
            i.setType("text/plain");
            i.putExtra(Intent.EXTRA_TEXT, text);
            startActivity(Intent.createChooser(i, "Share Liquid Lighting"));
        }
    }
}
