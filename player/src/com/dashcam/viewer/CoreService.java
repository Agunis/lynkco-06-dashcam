package com.dashcam.viewer;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.Service;
import android.content.Context;
import android.content.Intent;
import android.os.IBinder;
import android.util.Log;

/**
 * 录制守护服务（与悬浮窗解耦）。
 *
 * 背景：3.2 把 dashcamd 的启动权交给了 App，但原来的启动入口只有两个：
 *   - BootReceiver  —— 但它被"悬浮窗权限"的判断挡在前面（没权限直接 return）
 *   - OverlayService —— 只有用户开过悬浮窗才存在
 * 结果：不用悬浮窗的车友，装完重启后没有任何东西会拉起录制进程（U 盘自然也谈不上）。
 *
 * 这个服务由 BootReceiver 无条件启动，只做两件事：
 *   1) 确保 dashcamd 在跑（20 秒一次；开机前几轮更快，等 adbd 起来）
 *   2) 定期检查 /vendor 里的组件是不是 APK 里这一版，结果写进偏好供界面提示
 */
public class CoreService extends Service {
    private static final String TAG = "DashCamCore";
    private static final String CHANNEL = "dashcam_core";
    private static final long CHECK_MS = 20000;
    /** 组件检查要连 adb，比较重：每 15 轮（约 5 分钟）查一次 */
    private static final int STALE_EVERY = 15;
    /** 飞书机器人守护：每 3 轮（约 60 秒）确认一次 run.sh 还活着 */
    private static final int BOT_EVERY = 3;
    private int botMissStreak = 0;

    private volatile boolean running = true;
    private Thread worker;

    /** 幂等启动（BootReceiver / 设置页 / 主界面都可以调） */
    static void ensure(Context ctx) {
        if (ctx == null) return;
        try {
            ctx.startForegroundService(new Intent(ctx, CoreService.class));
        } catch (Exception e) {
            Log.w(TAG, "start CoreService failed: " + e);
        }
    }

    @Override
    public void onCreate() {
        super.onCreate();
        Adb.appCtx = getApplicationContext();
        Adb.ensureKey(getApplicationContext());
        startForeground(3, buildNotification());
        worker = new Thread(this::watchdog, "core-watchdog");
        worker.start();
        // 开机后自动拉起飞书机器人（已配置才生效，未配置会返回 no-config，无副作用）
        new Thread(() -> {
            try {
                Thread.sleep(15000);
            } catch (InterruptedException ignored) {
            }
            String r = Remote.ctl(this, "bot_start");
            Log.i(TAG, "boot bot_start -> " + r);
        }, "bot-boot").start();
        Log.i(TAG, "core service started");
    }

    private Notification buildNotification() {
        NotificationManager nm = getSystemService(NotificationManager.class);
        if (android.os.Build.VERSION.SDK_INT >= 26) {
            NotificationChannel ch = new NotificationChannel(CHANNEL, "录制守护",
                    NotificationManager.IMPORTANCE_MIN);
            ch.setShowBadge(false);
            nm.createNotificationChannel(ch);
        }
        return new Notification.Builder(this, CHANNEL)
                .setContentTitle("四路记录仪")
                .setContentText("录制守护中")
                .setSmallIcon(android.R.drawable.presence_video_online)
                .setOngoing(true)
                .build();
    }

    /** 是否有可用的外网（VALIDATED 的 INTERNET 能力） */
    private boolean hasInternet() {
        try {
            android.net.ConnectivityManager cm =
                    (android.net.ConnectivityManager) getSystemService(CONNECTIVITY_SERVICE);
            if (cm == null) return false;
            android.net.Network n = cm.getActiveNetwork();
            android.net.NetworkCapabilities c = cm.getNetworkCapabilities(n);
            return c != null
                    && c.hasCapability(android.net.NetworkCapabilities.NET_CAPABILITY_INTERNET)
                    && c.hasCapability(android.net.NetworkCapabilities.NET_CAPABILITY_VALIDATED);
        } catch (Exception e) {
            Log.w(TAG, "hasInternet failed: " + e);
            return false;
        }
    }

    private void watchdog() {
        StatusStream.start(this);
        int round = 0;
        // 开机让路：桌面还在画的时候别来做组件检查（componentStale 要连 adb，最贵的一项）
        try {
            Thread.sleep(12000);
        } catch (InterruptedException e) {
            return;
        }
        while (running) {
            try {
                // 组件版本：跑的还是旧 daemon 时不要当成"已就绪"，
                // 否则旧进程（3.1 由 HAL 拉起、看不到 U 盘）会一直占着单实例锁。
                if (round > 0 && round % STALE_EVERY == 0) {
                    boolean stale = Installer.componentStale(this);
                    getSharedPreferences("sys", MODE_PRIVATE).edit()
                            .putBoolean("stale", stale).apply();
                    if (stale) Log.w(TAG, "components in /vendor are stale; start 一键启用");
                }
                // 注意：即使组件是旧的也先把它拉起来（旧 daemon 总比不录好），
                // "组件旧版"只用来提示界面，不用来决定要不要录。
                if (!Daemon.isRunning(this)) {
                    String err = Daemon.ensureRunning(this);
                    if (err != null) Log.w(TAG, "daemon: " + err);
                }
                // 状态栏状态项：SystemUI 重启后不会重读旧通知，这里每轮补发一次
                //（同一条通知，幂等；没开这个功能就什么都不做）
                try {
                    if (StatusBarItem.enabled(this)) {
                        // 优先用 daemon 推过来的状态（零唤醒）；只有推送没连上时才去读一次 HTTP，
                        // 以前是每轮都读，等于 App 轮询 —— 车友反馈「阻止休眠」的一环。
                        String st = StatusStream.alive() ? StatusStream.asStatusText()
                                : Remote.statusText(this);
                        if (st != null) {
                            StatusBarItem.update(this, StatusBarItem.stateFromStatus(st),
                                    "点开可暂停/继续");
                        }
                    }
                } catch (Throwable ignored) {
                }
                // 有外网时自动开车机热点（手机连上就能看录像）
                // 判定用 ConnectivityManager（App 有完整权限），比 daemon 里 ping 可靠：
                // 这台车的移动数据走 eth0/usb0，gsm.network.type 一直是 Unknown。
                if (round % 1 == 0
                        && getSharedPreferences("ui", MODE_PRIVATE).getBoolean("auto_tether_on", false)
                        && !PlatformKit.isTetheringOn(this)
                        && hasInternet()) {
                    Log.i(TAG, "auto tether: internet ok, hotspot off -> turning on");
                    PlatformKit.setTethering(this, true);
                }
                // 飞书机器人：run.sh 里虽然有 restart 循环，但 run.sh 自己挂了就没人管了。
                // 之前只有开机和手动点「重启机器人」会拉起，App 被强停后就不恢复。
                if (round > 0 && round % BOT_EVERY == 0 && botMissStreak < 10) {
                    if (!Bot.supervisorRunning(this)) {
                        String err = Bot.start(this);
                        if (err == null) {
                            botMissStreak = 0;
                            Log.i(TAG, "bot supervisor started");
                        } else {
                            botMissStreak++;
                            Log.w(TAG, "bot supervisor: " + err + " (" + botMissStreak + ")");
                        }
                    } else {
                        botMissStreak = 0;
                    }
                }
            } catch (Exception e) {
                Log.w(TAG, "watchdog round failed: " + e);
            }
            round++;
            // 开机早期 adbd 可能还没起来，前 5 轮用 4 秒间隔快速重试
            long sleep = round <= 5 ? 4000 : CHECK_MS;
            try {
                Thread.sleep(sleep);
            } catch (InterruptedException e) {
                return;
            }
        }
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId) {
        if (intent != null && "show_status_panel".equals(intent.getAction())) {
            StatusPanelOverlay.show(this);
            return START_STICKY;
        }
        return START_STICKY;
    }

    @Override
    public void onDestroy() {
        running = false;
        if (worker != null) worker.interrupt();
        super.onDestroy();
    }

    @Override
    public IBinder onBind(Intent intent) {
        return null;
    }
}
