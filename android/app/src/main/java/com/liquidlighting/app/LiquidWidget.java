package com.liquidlighting.app;

import android.app.PendingIntent;
import android.appwidget.AppWidgetManager;
import android.appwidget.AppWidgetProvider;
import android.content.ComponentName;
import android.content.Context;
import android.content.Intent;
import android.widget.RemoteViews;

import org.json.JSONArray;
import org.json.JSONObject;

/** Home-screen widget: All off (runs natively) + up to three favorite scenes (open the app and apply). */
public class LiquidWidget extends AppWidgetProvider {
    static final String ACTION_ALL_OFF = "com.liquidlighting.app.ALL_OFF";
    static final int[] SCENE_IDS = { R.id.btn_s1, R.id.btn_s2, R.id.btn_s3 };

    @Override
    public void onReceive(Context ctx, Intent intent) {
        if (ACTION_ALL_OFF.equals(intent.getAction())) { NativeActions.allOff(ctx); return; }
        super.onReceive(ctx, intent);
    }

    @Override
    public void onUpdate(Context ctx, AppWidgetManager mgr, int[] ids) {
        for (int id : ids) mgr.updateAppWidget(id, build(ctx));
    }

    static void refreshAll(Context ctx) {
        AppWidgetManager mgr = AppWidgetManager.getInstance(ctx);
        int[] ids = mgr.getAppWidgetIds(new ComponentName(ctx, LiquidWidget.class));
        for (int id : ids) mgr.updateAppWidget(id, build(ctx));
    }

    static RemoteViews build(Context ctx) {
        RemoteViews rv = new RemoteViews(ctx.getPackageName(), R.layout.widget);
        int flags = PendingIntent.FLAG_UPDATE_CURRENT | PendingIntent.FLAG_IMMUTABLE;

        Intent off = new Intent(ctx, LiquidWidget.class).setAction(ACTION_ALL_OFF);
        rv.setOnClickPendingIntent(R.id.btn_off, PendingIntent.getBroadcast(ctx, 0, off, flags));

        JSONObject st = NativeActions.state(ctx);
        JSONArray scenes = st.optJSONArray("scenes");
        for (int i = 0; i < SCENE_IDS.length; i++) {
            String name = (scenes != null && i < scenes.length()) ? scenes.optString(i) : "";
            if (name.length() == 0) { rv.setViewVisibility(SCENE_IDS[i], android.view.View.GONE); continue; }
            rv.setViewVisibility(SCENE_IDS[i], android.view.View.VISIBLE);
            rv.setTextViewText(SCENE_IDS[i], name);
            Intent open = new Intent(ctx, MainActivity.class)
                    .setAction(Intent.ACTION_MAIN)
                    .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_SINGLE_TOP)
                    .putExtra("ll_action", "{\"scene\":" + JSONObject.quote(name) + "}");
            rv.setOnClickPendingIntent(SCENE_IDS[i], PendingIntent.getActivity(ctx, 100 + i, open, flags));
        }
        return rv;
    }
}
