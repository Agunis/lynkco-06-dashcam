package com.dashcam.viewer;

import android.content.Context;
import android.content.pm.PackageManager;
import android.net.ConnectivityManager;
import android.os.Handler;
import android.provider.Settings;
import android.util.Log;

import java.lang.reflect.Method;
import java.lang.reflect.Proxy;

/**
 * WiFi 热点开关。
 *
 * 车机的热点由 root 侧的 dashcamd 代劳：App 只发一条
 *   GET /ctl?cmd=tether_on|tether_off&k=<token>
 * daemon（uid=0）用 app_process 调 ConnectivityManager.startTethering，
 * 这样不需要 TETHER_PRIVILEGED、也不需要平台签名。
 *
 * 注意：ADB 那个开关已经删掉了 —— 这台车的「ADB模式」是车身侧的 USB mux
 * （车辆信号 0x12000 bit 0x20），Android 的 persist.sys.usb.config 动不了它。
 */
final class PlatformKit {
    private static final String TAG = "DashCamPlatform";

    private PlatformKit() {}

    /** 热点真实的开关状态（daemon 看 init.svc.hostapd） */
    static String tetherState(Context c) {
        String st = Remote.statusText(c);
        if (st == null) return "";
        for (String line : st.split("\n")) {
            if (line.startsWith("tether=")) return line.substring(7).trim();
        }
        return "";
    }

    static boolean isTetheringOn(Context c) {
        return "on".equals(tetherState(c));
    }

    /**
     * 悬浮窗（显示在其他应用上层）权限：先用 App 自带的 adb 直接 appops 授权（root 通道，
     * 不需要用户点系统设置），失败再返回 false 让界面引导去系统页面。
     */
    static boolean grantOverlay(Context c) {
        if (android.provider.Settings.canDrawOverlays(c)) return true;
        // 优先让录制进程代劳（它本身是 root，不依赖 adbd —— adb 有时起不来）
        try {
            String r = Remote.ctl(c, "overlay_grant");
            Log.i(TAG, "grant overlay via daemon: " + r);
            if (android.provider.Settings.canDrawOverlays(c)) return true;
        } catch (Exception e) {
            Log.w(TAG, "grant overlay via daemon failed: " + e);
        }
        Adb adb = new Adb();
        try {
            adb.connect();
            adb.ensureRoot();
            String out = adb.exec("appops set " + c.getPackageName() + " SYSTEM_ALERT_WINDOW allow 2>&1");
            String chk = adb.exec("appops get " + c.getPackageName() + " SYSTEM_ALERT_WINDOW");
            Log.i(TAG, "grant overlay by adb: " + out.trim() + " | " + chk.trim());
        } catch (Exception e) {
            Log.w(TAG, "grant overlay failed: " + e);
        } finally {
            adb.close();
        }
        return android.provider.Settings.canDrawOverlays(c);
    }

    /** 开/关热点；返回给人看的结果 */
    static String setTethering(Context c, boolean on) {
        String r = Remote.ctl(c, on ? "tether_on" : "tether_off");
        if (r != null && r.startsWith("OK")) {
            Log.i(TAG, "ctl tether -> " + r);
            return on ? "已开启 WiFi 热点" : "已关闭 WiFi 热点";
        }
        Log.w(TAG, "ctl tether failed: " + r);
        if (r != null && r.startsWith("ERR")) {
            return "操作失败：" + r;
        }
        return "操作失败：录制进程没在跑？";
    }
}
