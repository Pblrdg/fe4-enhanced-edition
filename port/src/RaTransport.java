package org.libsdl.app;

import android.app.Activity;
import android.app.AlertDialog;
import android.text.InputType;
import android.widget.EditText;
import android.widget.LinearLayout;
import java.io.ByteArrayOutputStream;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.URL;
import java.nio.charset.StandardCharsets;
import java.util.Arrays;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.atomic.AtomicInteger;
import javax.net.ssl.HttpsURLConnection;

/** Android HTTPS transport for the optional rcheevos client. No passwords or tokens
 * are written to disk, logged, or included in the APK. No custom trust manager. */
public final class RaTransport {
    private static final ExecutorService workers = Executors.newFixedThreadPool(2);
    private static final ConcurrentHashMap<Integer, byte[]> completed = new ConcurrentHashMap<>();
    private static final AtomicInteger generation = new AtomicInteger();
    private static final AtomicInteger loginGeneration = new AtomicInteger();
    private static final int MAX_BODY = 16 * 1024 * 1024;
    private static final String USER_AGENT = "FE4EnhancedAndroid/0.9.0 (Android) rcheevos/11.6.0";

    private static byte[] packet(int status, byte[] body) {
        byte[] out = new byte[body.length + 4];
        out[0] = (byte)(status >>> 24); out[1] = (byte)(status >>> 16);
        out[2] = (byte)(status >>> 8); out[3] = (byte)status;
        System.arraycopy(body, 0, out, 4, body.length);
        return out;
    }
    public static void startRequest(int id, String url, String post, String contentType) {
        final int epoch = generation.get();
        workers.execute(() -> {
            byte[] response = packet(0, new byte[0]);
            HttpsURLConnection connection = null;
            byte[] payload = null;
            try {
                URL target = new URL(url);
                String host = target.getHost();
                if (!"https".equalsIgnoreCase(target.getProtocol()) ||
                    !("retroachievements.org".equalsIgnoreCase(host) ||
                      "www.retroachievements.org".equalsIgnoreCase(host)) ||
                    target.getUserInfo() != null ||
                    (target.getPort() != -1 && target.getPort() != 443)) {
                    throw new IllegalArgumentException("Invalid API endpoint");
                }
                connection = (HttpsURLConnection)target.openConnection();
                connection.setInstanceFollowRedirects(false);
                connection.setConnectTimeout(12000);
                connection.setReadTimeout(15000);
                connection.setUseCaches(false);
                connection.setRequestProperty("User-Agent", USER_AGENT);
                connection.setRequestProperty("Accept", "application/json");
                if (post != null) {
                    connection.setRequestMethod("POST");
                    connection.setDoOutput(true);
                    connection.setRequestProperty("Content-Type", contentType != null ?
                        contentType : "application/x-www-form-urlencoded");
                    payload = post.getBytes(StandardCharsets.UTF_8);
                    connection.setFixedLengthStreamingMode(payload.length);
                    try (OutputStream stream = connection.getOutputStream()) { stream.write(payload); }
                }
                int status = connection.getResponseCode();
                InputStream source = status >= 400 ? connection.getErrorStream() : connection.getInputStream();
                try (InputStream stream = source; ByteArrayOutputStream body = new ByteArrayOutputStream()) {
                    if (stream != null) {
                        byte[] block = new byte[8192]; int n;
                        while ((n = stream.read(block)) != -1) {
                            if (body.size() + n > MAX_BODY) throw new IllegalStateException("Response too large");
                            body.write(block, 0, n);
                        }
                    }
                    response = packet(status, body.toByteArray());
                }
            } catch (Exception ignored) {
                // Do not log URLs, request bodies, exceptions or credentials.
            } finally {
                if (payload != null) Arrays.fill(payload, (byte)0);
                if (connection != null) connection.disconnect();
                synchronized (completed) {
                    if (generation.get() == epoch) completed.put(id, response);
                }
            }
        });
    }
    public static byte[] poll(int id) { return completed.remove(id); }

    private static byte[][] credentials;
    private static AlertDialog dialog; // touched only on Android UI thread
    private static volatile Activity loginActivity;
    private static synchronized void clearCredentials() {
        if (credentials != null) for (byte[] a : credentials) Arrays.fill(a, (byte)0);
        credentials = null;
    }
    private static synchronized void finishLogin(int epoch, byte[][] result) {
        if (loginGeneration.get() == epoch) {
            clearCredentials(); credentials = result;
        } else for (byte[] a : result) Arrays.fill(a, (byte)0);
    }
    public static synchronized byte[][] takeLogin() {
        byte[][] result = credentials; credentials = null; return result;
    }
    public static void requestLogin(Activity activity) {
        final int epoch = loginGeneration.incrementAndGet();
        clearCredentials(); loginActivity = activity;
        activity.runOnUiThread(() -> {
            if (loginGeneration.get() != epoch) return;
            if (activity.isFinishing()) { finishLogin(epoch, new byte[0][]); return; }
            try {
                LinearLayout layout = new LinearLayout(activity);
                layout.setOrientation(LinearLayout.VERTICAL);
                int padding = Math.round(20 * activity.getResources().getDisplayMetrics().density);
                layout.setPadding(padding, 0, padding, 0);
                EditText user = new EditText(activity);
                user.setHint("RetroAchievements username");
                user.setSingleLine(true);
                user.setInputType(InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS);
                EditText pass = new EditText(activity);
                pass.setHint("Password");
                pass.setSingleLine(true);
                pass.setInputType(InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_VARIATION_PASSWORD);
                if (android.os.Build.VERSION.SDK_INT >= 26) {
                    user.setImportantForAutofill(android.view.View.IMPORTANT_FOR_AUTOFILL_NO);
                    pass.setImportantForAutofill(android.view.View.IMPORTANT_FOR_AUTOFILL_NO);
                }
                layout.addView(user); layout.addView(pass);
                dialog = new AlertDialog.Builder(activity)
                    .setTitle("RetroAchievements - Casual")
                    .setMessage("Sign in to retroachievements.org. Your password is not saved.")
                    .setView(layout)
                    .setPositiveButton("Sign in", (d, which) -> {
                        byte[] u = user.getText().toString().trim().getBytes(StandardCharsets.UTF_8);
                        byte[] p = pass.getText().toString().getBytes(StandardCharsets.UTF_8);
                        pass.getText().clear(); user.getText().clear();
                        if (u.length == 0 || p.length == 0 || u.length >= 128 || p.length >= 1024) {
                            Arrays.fill(p, (byte)0); finishLogin(epoch, new byte[0][]);
                        } else finishLogin(epoch, new byte[][] {u, p});
                    })
                    .setNegativeButton("Cancel", (d, which) -> {
                        pass.getText().clear(); finishLogin(epoch, new byte[0][]);
                    })
                    .setOnCancelListener(d -> {
                        pass.getText().clear(); finishLogin(epoch, new byte[0][]);
                    })
                    .create();
                dialog.setOnDismissListener(d -> { pass.getText().clear(); dialog = null; });
                if (dialog.getWindow() != null) dialog.getWindow().addFlags(android.view.WindowManager.LayoutParams.FLAG_SECURE);
                dialog.show();
            } catch (Exception ignored) { finishLogin(epoch, new byte[0][]); }
        });
    }
    public static void cancelLogin() {
        loginGeneration.incrementAndGet(); clearCredentials();
        Activity a = loginActivity; loginActivity = null;
        if (a != null) a.runOnUiThread(() -> { if (dialog != null) dialog.dismiss(); });
    }
    public static void cancelAll() {
        synchronized (completed) { generation.incrementAndGet(); completed.clear(); }
        cancelLogin();
    }
    private RaTransport() {}
}
