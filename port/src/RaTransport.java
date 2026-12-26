package org.libsdl.app;

import android.app.Activity;
import android.app.AlertDialog;
import android.text.InputType;
import android.widget.EditText;
import android.widget.CheckBox;
import android.content.Context;
import android.content.SharedPreferences;
import android.security.keystore.KeyGenParameterSpec;
import android.security.keystore.KeyProperties;
import android.util.Base64;
import java.security.KeyStore;
import javax.crypto.KeyGenerator;
import javax.crypto.SecretKey;
import javax.crypto.Cipher;
import javax.crypto.spec.GCMParameterSpec;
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

/** Android HTTPS transport for the optional rcheevos client. Passwords are never persisted; an optional token is encrypted with Android Keystore. No custom trust manager. */
public final class RaTransport {
    private static final ExecutorService workers = Executors.newFixedThreadPool(2);
    private static final ConcurrentHashMap<Integer, byte[]> completed = new ConcurrentHashMap<>();
    private static final AtomicInteger generation = new AtomicInteger();
    private static final AtomicInteger loginGeneration = new AtomicInteger();
    private static final int MAX_BODY = 16 * 1024 * 1024;
    // Exact User-Agent registered by RAdmin on 24/12/2026 (Casual).
    // Keep it until the project confirms how the new version is registered.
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

    private static final String PREF="fe4_ra_session", ALIAS="fe4_ra_token_v1";
    private static SecretKey sessionKey(boolean create) throws Exception{
        KeyStore ks=KeyStore.getInstance("AndroidKeyStore");ks.load(null);
        if(ks.containsAlias(ALIAS))return (SecretKey)ks.getKey(ALIAS,null);
        if(!create)return null;
        KeyGenerator gen=KeyGenerator.getInstance(KeyProperties.KEY_ALGORITHM_AES,"AndroidKeyStore");
        gen.init(new KeyGenParameterSpec.Builder(ALIAS,KeyProperties.PURPOSE_ENCRYPT|KeyProperties.PURPOSE_DECRYPT)
            .setBlockModes(KeyProperties.BLOCK_MODE_GCM).setEncryptionPaddings(KeyProperties.ENCRYPTION_PADDING_NONE)
            .setKeySize(256).build());
        return gen.generateKey();
    }
    public static synchronized void forgetSession(Activity activity){
        try{
            activity.getSharedPreferences(PREF,Context.MODE_PRIVATE).edit().clear().commit();
            KeyStore ks=KeyStore.getInstance("AndroidKeyStore");ks.load(null);ks.deleteEntry(ALIAS);
        }catch(Exception ignored){}
    }
    public static synchronized void storeSession(Activity activity,String user,String token){
        byte[] plain=null;
        try{
            if(user.isEmpty()||token.isEmpty()||user.indexOf('\n')>=0||token.indexOf('\n')>=0)return;
            plain=(user+"\n"+token).getBytes(StandardCharsets.UTF_8);
            if(plain.length>1150)return;
            Cipher cipher=Cipher.getInstance("AES/GCM/NoPadding");
            cipher.init(Cipher.ENCRYPT_MODE,sessionKey(true));
            byte[] ciphertext=cipher.doFinal(plain);
            activity.getSharedPreferences(PREF,Context.MODE_PRIVATE).edit()
                .putString("iv",Base64.encodeToString(cipher.getIV(),Base64.NO_WRAP))
                .putString("token",Base64.encodeToString(ciphertext,Base64.NO_WRAP)).commit();
        }catch(Exception ignored){forgetSession(activity);}
        finally{if(plain!=null)Arrays.fill(plain,(byte)0);}
    }
    private static synchronized byte[][] savedSession(Activity activity){
        byte[] plain=null;
        try{
            SharedPreferences p=activity.getSharedPreferences(PREF,Context.MODE_PRIVATE);
            String entry=p.getString("token",null),iv=p.getString("iv",null);
            if(entry==null||iv==null)return null;
            if(entry.length()>2048||iv.length()>64)throw new IllegalStateException();
            SecretKey key=sessionKey(false);if(key==null)throw new IllegalStateException();
            Cipher cipher=Cipher.getInstance("AES/GCM/NoPadding");
            cipher.init(Cipher.DECRYPT_MODE,key,new GCMParameterSpec(128,Base64.decode(iv,Base64.NO_WRAP)));
            plain=cipher.doFinal(Base64.decode(entry,Base64.NO_WRAP));
            int cut=0;while(cut<plain.length&&plain[cut]!='\n')cut++;
            if(cut<=0||cut>=128||plain.length-cut-1<=0||plain.length-cut-1>=1024)throw new IllegalStateException();
            return new byte[][]{Arrays.copyOfRange(plain,0,cut),Arrays.copyOfRange(plain,cut+1,plain.length),new byte[]{3}};
        }catch(Exception ignored){forgetSession(activity);return null;}
        finally{if(plain!=null)Arrays.fill(plain,(byte)0);}
    }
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
        byte[][] saved=savedSession(activity);
        if(saved!=null){finishLogin(epoch,saved);return;}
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
                CheckBox remember=new CheckBox(activity);
                remember.setText("Remember login securely");remember.setChecked(false);
                layout.addView(user); layout.addView(pass);layout.addView(remember);
                dialog = new AlertDialog.Builder(activity)
                    .setTitle("RetroAchievements - Casual")
                    .setMessage("Sign in to retroachievements.org. Your password is not saved. Remember login stores only an encrypted session token.")
                    .setView(layout)
                    .setPositiveButton("Sign in", (d, which) -> {
                        byte[] u = user.getText().toString().trim().getBytes(StandardCharsets.UTF_8);
                        byte[] p = pass.getText().toString().getBytes(StandardCharsets.UTF_8);
                        pass.getText().clear(); user.getText().clear();
                        if (u.length == 0 || p.length == 0 || u.length >= 128 || p.length >= 1024) {
                            Arrays.fill(p, (byte)0); finishLogin(epoch, new byte[0][]);
                        } else finishLogin(epoch, new byte[][] {u, p, new byte[]{(byte)(remember.isChecked()?2:1)}});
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
