package com.liquidlighting.app;

import android.content.Context;
import android.content.SharedPreferences;

import java.io.OutputStream;
import java.net.HttpURLConnection;
import java.net.URL;
import java.nio.charset.StandardCharsets;

import org.json.JSONArray;
import org.json.JSONObject;

/** State the web app syncs to the native side, plus actions that run with the UI closed. */
public class NativeActions {
    static final String PREFS = "liquid";

    static JSONObject state(Context ctx) {
        try {
            SharedPreferences p = ctx.getSharedPreferences(PREFS, Context.MODE_PRIVATE);
            return new JSONObject(p.getString("state", "{}"));
        } catch (Exception e) {
            return new JSONObject();
        }
    }

    static void saveState(Context ctx, String json) {
        ctx.getSharedPreferences(PREFS, Context.MODE_PRIVATE).edit().putString("state", json).apply();
    }

    private static void post(String url, String body) {
        HttpURLConnection c = null;
        try {
            c = (HttpURLConnection) new URL(url).openConnection();
            c.setConnectTimeout(2500);
            c.setReadTimeout(2500);
            c.setRequestMethod("POST");
            c.setRequestProperty("Content-Type", "application/json");
            c.setDoOutput(true);
            OutputStream o = c.getOutputStream();
            o.write(body.getBytes(StandardCharsets.UTF_8));
            o.close();
            c.getResponseCode();
        } catch (Exception ignored) {
        } finally {
            if (c != null) c.disconnect();
        }
    }

    /** Turns everything off: every known WLED host directly, and the hub (for Govee/DMX) if one is set. */
    static void allOff(final Context ctx) {
        new Thread(new Runnable() {
            @Override public void run() {
                JSONObject st = state(ctx);
                JSONArray hosts = st.optJSONArray("wled");
                if (hosts != null)
                    for (int i = 0; i < hosts.length(); i++)
                        post("http://" + hosts.optString(i) + "/json/state", "{\"on\":false}");
                String hub = st.optString("hub", "");
                if (hub.length() > 0) post(hub + "/api/scene", "{\"all\":\"off\"}");
            }
        }).start();
    }
}
