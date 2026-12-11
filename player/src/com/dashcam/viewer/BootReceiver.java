package com.dashcam.viewer;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.provider.Settings;
import android.util.Log;

/**
 * 开机（或应用更新）后拉起后台组件。
 *
 * 注意顺序：**录制守护必须在"悬浮窗权限"判断之前**。
 * 3.2 曾把拉起 dashcamd 的代码放在 `if (!canDrawOverlays) return;` 之后，
 * 结果不用悬浮窗的用户重启后根本没有录制进程。
 */
public class BootReceiver extends BroadcastReceiver {
    private static final String TAG = "DashCamBoot";

    @Override
    public void onReceive(Context ctx, Intent intent) {
        if (ctx == null) return;
        String action = intent == null ? "" : intent.getAction();
        Log.i(TAG, "boot event: " + action);

        // Adb 的密钥/上下文要尽早准备好：下面所有 root 操作都依赖它。
        // 但 RSA keygen 不能放在广播主线程（首次开机要几百毫秒，会拖住开机广播队列）。
        final Context app = ctx.getApplicationContext();
        Adb.appCtx = app;
        new Thread(() -> Adb.ensureKey(app), "adb-key").start();

        // ---- 1. 录制守护（与悬浮窗无关，无条件拉起）----
        CoreService.ensure(ctx);
        new Thread(() -> {
            try {
                Thread.sleep(15000);      // 开机让路：先让桌面画出来
            } catch (InterruptedException e) {
                return;
            }
            for (int i = 0; i < 10; i++) {
                try {
                    Thread.sleep(5000);
                } catch (InterruptedException ignored) {
                    return;
                }
                if (Daemon.isRunning(ctx)) return;
                String err = Daemon.ensureRunning(ctx);
                if (err == null) {
                    Log.i(TAG, "dashcamd started on boot (attempt " + (i + 1) + ")");
                    return;
                }
                Log.w(TAG, "dashcamd start attempt " + (i + 1) + ": " + err);
            }
        }, "daemon-boot").start();

        // ---- 2. 远程访问：默认开机自启（adbd 起来可能要几秒，重试几次）----
        boolean botAuto = ctx.getSharedPreferences("sys", Context.MODE_PRIVATE)
                .getBoolean("botAuto", true);
        if (botAuto) {
            new Thread(() -> {
                try {
                    Thread.sleep(30000);
                } catch (InterruptedException e) {
                    return;
                }
                for (int i = 0; i < 8; i++) {
                    try {
                        Thread.sleep(4000);
                    } catch (InterruptedException ignored) {
                        return;
                    }
                    if (Bot.isRunning(ctx)) return;
                    String err = Bot.start(ctx);
                    if (err == null) {
                        Log.i(TAG, "bot started on boot (attempt " + (i + 1) + ")");
                        return;
                    }
                    Log.w(TAG, "bot start attempt " + (i + 1) + ": " + err);
                }
            }, "bot-boot").start();
        }

        // ---- 3. 悬浮窗 / 转向补盲（需要权限；失败不影响录制）----
        if (!Settings.canDrawOverlays(ctx)) {
            Log.w(TAG, "overlay permission missing, skip overlay/blind");
            return;
        }
        boolean overlay = ctx.getSharedPreferences("ui", Context.MODE_PRIVATE)
                .getBoolean("overlay", false);
        if (overlay) {
            try {
                ctx.startForegroundService(new Intent(ctx, OverlayService.class));
                Log.i(TAG, "overlay service started on boot");
            } catch (Exception e) {
                Log.e(TAG, "start overlay failed", e);
            }
        }
        if (BlindSpotService.enabled(ctx)) {
            BlindSpotService.apply(ctx);
        }
    }
}
