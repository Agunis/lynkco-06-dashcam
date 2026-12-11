package com.dashcam.viewer;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.content.Context;
import android.content.Intent;
import android.graphics.drawable.Icon;
import android.os.Build;
import android.os.Bundle;

/**
 * 「原生状态栏状态项」的 App 端。
 *
 * 机制（反向自车机 /system/app/GeelyAutoSystemUIPlugin）：
 *   1. 插件宿主按 {@code com.flyme.auto.plugin.action.PLUGIN_STATUS_BAR} 找到我们的
 *      {@link com.dashcam.viewer.plugin.StatusBarPluginService}（槽位 STATUS_BAR_DVR=0x20）；
 *   2. 我们发一条通知，extras 里带 {@code flag_status_icon_notification=true} 和
 *      {@code flag_status_icon_id=0x20}、{@code flag_status_icon_icon}；
 *   3. SystemUI 的 StatusIconManager 用它建 StatusIconInfo，按 id 找到同 id 的插件，
 *      状态栏上就出现图标，点开是插件里那个面板。
 *
 * 所以这个类的全部工作就是：把「录制状态」塞进一条通知，状态变了重发一次。
 */
public final class StatusBarItem {

    /** 槽位：STATUS_BAR_DVR，与插件 getID() 必须一致。 */
    public static final int SLOT_ID = 0x27;   // 未知槽位：宿主会走 RemoteViews 分支，能自绘

    private static final int NOTIF_ID = 0x445243;      // "DRC"
    private static final String CHANNEL = "dashcam_status";
    private static final String PREFS = "ui";
    private static final String KEY = "status_bar_item";

    private StatusBarItem() {
    }

    public static boolean enabled(Context c) {
        return c.getSharedPreferences(PREFS, Context.MODE_PRIVATE).getBoolean(KEY, true);
    }

    public static void setEnabled(Context c, boolean on) {
        c.getSharedPreferences(PREFS, Context.MODE_PRIVATE).edit().putBoolean(KEY, on).apply();
    }

    /** 状态常量：定义在 StatusIcon（图标就是按这三个状态画的），这里保留别名给调用方。 */
    public static final int STATE_REC = StatusIcon.STATE_REC;
    public static final int STATE_PAUSED = StatusIcon.STATE_PAUSED;
    public static final int STATE_ERROR = StatusIcon.STATE_ERROR;

    /** 图标是画出来的位图（宿主会给资源图标统一染色，RemoteViews 里的位图不受影响）。 */
    private static android.graphics.Bitmap coloredBitmap(int state) {
        return StatusIcon.render(state);
    }

    /** 从 /status 文本判断状态：写失败/相机异常/拿不到状态 → 红 */
    public static int stateFromStatus(String status) {
        if (status == null) return -1;   // 拿不到状态 ≠ 异常，别来回抖
        boolean rec = false, bad = false;
        for (String line : status.split("\n")) {
            if (line.startsWith("rec=")) rec = "1".equals(line.substring(4).trim());
            else if (line.startsWith("writefail=")) {
                try {
                    bad |= Integer.parseInt(line.substring(10).trim()) > 0;
                } catch (Exception ignored) {
                }
            } else if (line.startsWith("cam=")) {
                bad |= !"ok".equals(line.substring(4).trim());
            }
        }
        if (bad) return STATE_ERROR;
        return rec ? STATE_REC : STATE_PAUSED;
    }

    /** 兼容旧调用：true=录制中 */
    public static void update(Context c, boolean recording, String detail) {
        update(c, recording ? STATE_REC : STATE_PAUSED, detail);
    }

    /** 状态变化时调用；detail 是面板里那行小字（时间/分段等）。 */
    private static int lastPostedState = -1;
    private static long lastPostedAt = 0;

    public static void update(Context c, int state, String detail) {
        if (c == null || state < 0) return;
        long nowMs = System.currentTimeMillis();
        if (state == lastPostedState && nowMs - lastPostedAt < 30000) return;
        final boolean recording = state == STATE_REC;
        if (!enabled(c)) {
            clear(c);
            return;
        }
        try {
            NotificationManager nm = c.getSystemService(NotificationManager.class);
            if (nm == null) return;
            if (Build.VERSION.SDK_INT >= 26) {
                NotificationChannel ch = new NotificationChannel(CHANNEL, "状态栏状态",
                        NotificationManager.IMPORTANCE_MIN);
                ch.setShowBadge(false);
                ch.enableLights(false);
                ch.enableVibration(false);
                ch.setSound(null, null);
                nm.createNotificationChannel(ch);
            }
            PendingIntent piOpen = PendingIntent.getActivity(c, 21,
                    new Intent(c, MainActivity.class)
                            .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_SINGLE_TOP),
                    PendingIntent.FLAG_UPDATE_CURRENT | PendingIntent.FLAG_IMMUTABLE);
            // 点图标只弹悬浮小卡片，不打开 App 界面
            PendingIntent piPanel = PendingIntent.getService(c, 23,
                    new Intent(c, CoreService.class).setAction("show_status_panel"),
                    PendingIntent.FLAG_UPDATE_CURRENT | PendingIntent.FLAG_IMMUTABLE);
            PendingIntent piToggle = PendingIntent.getBroadcast(c, 22,
                    new Intent(c, StatusBarActionReceiver.class).putExtra("cmd", "toggle"),
                    PendingIntent.FLAG_UPDATE_CURRENT | PendingIntent.FLAG_IMMUTABLE);

            String stateText = state == STATE_ERROR ? "录制异常"
                    : (state == STATE_PAUSED ? "已暂停" : "录制中");
            Notification.Builder b = new Notification.Builder(c, CHANNEL)
                    .setSmallIcon(R.drawable.ic_stat_dashcam)
                    .setContentTitle("四路记录仪")
                    .setContentText(stateText)
                    .setContentIntent(piOpen)
                    .setOngoing(true)
                    .setOnlyAlertOnce(true)
                    .setShowWhen(false);

            android.graphics.Bitmap bmp = coloredBitmap(state);
            android.graphics.drawable.Icon icon = bmp != null
                    ? android.graphics.drawable.Icon.createWithBitmap(bmp)
                    : android.graphics.drawable.Icon.createWithResource(c, R.drawable.ic_stat_dashcam);
            android.widget.RemoteViews rv =
                    new android.widget.RemoteViews(c.getPackageName(), R.layout.status_bar_icon);
            if (bmp != null) rv.setImageViewBitmap(R.id.sb_icon, bmp);
            rv.setOnClickPendingIntent(R.id.sb_icon, piPanel);
            Bundle ex = new Bundle();
            ex.putBoolean("flag_status_icon_notification", true);
            ex.putInt("flag_status_icon_id", SLOT_ID);
            ex.putParcelable("flag_status_icon_icon", icon);
            ex.putParcelable("flag_status_icon_remote_view", rv);

            ex.putString("flag_status_icon_describe", "四路记录仪：" + stateText);
            ex.putInt("flag_status_icon_rank", 0);
            ex.putString("dashcam_state", recording ? "rec" : "paused");
            ex.putString("dashcam_text", detail == null ? "" : detail);
            ex.putParcelable("dashcam_pi_toggle", piToggle);
            ex.putParcelable("dashcam_pi_open", piOpen);
            b.setExtras(ex);
            nm.notify(NOTIF_ID, b.build());
            lastPostedState = state;
            lastPostedAt = nowMs;
        } catch (Throwable ignored) {
            // 状态项只是锦上添花，任何异常都不该影响录制/播放
        }
    }



    /** 绕过节流：SystemUI 重启后要立刻补发一次，否则图标要等下一次状态变化才回来 */
    public static void forceUpdate(Context c, int state, String detail) {
        lastPostedState = -1;
        lastPostedAt = 0;
        update(c, state, detail);
    }

    public static void clear(Context c) {
        try {
            NotificationManager nm = c.getSystemService(NotificationManager.class);
            if (nm != null) nm.cancel(NOTIF_ID);
        } catch (Throwable ignored) {
        }
    }
}
