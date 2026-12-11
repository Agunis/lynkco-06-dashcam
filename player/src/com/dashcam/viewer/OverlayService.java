package com.dashcam.viewer;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.Service;
import android.content.Context;
import android.content.Intent;
import android.graphics.Color;
import android.graphics.PixelFormat;
import android.os.Handler;
import android.os.IBinder;
import android.os.Looper;
import android.util.Log;
import android.view.Gravity;
import android.view.MotionEvent;
import android.view.View;
import android.view.WindowManager;
import android.widget.Toast;

import java.io.File;
import java.io.FileOutputStream;
import java.util.Locale;

/**
 * 悬浮窗：颜色表示录制状态，点一下把最近 5 段录像标记为保留。
 *
 * 绿 = 正在录制；橙 = 未在录制（或已暂停）；红 = 找不到录像目录
 * 点击：写 protect.req，由录制进程把最近 5 段（含正在录的）标记为事件保留。
 */
public class OverlayService extends Service {
    private static final String TAG = "DashCamOverlay";
    private static final String CHANNEL = "dashcam_overlay";
    private static final int SIZE_DP = 56;
    // 默认位置（用户指定，单位 px；y 是相对内容区顶部）
    static final int DEFAULT_X = 58;
    static final int DEFAULT_Y = 156;

    private WindowManager wm;
    private LensView dot;
    private WindowManager.LayoutParams params;
    private final Handler ui = new Handler(Looper.getMainLooper());
    private volatile boolean running = true;
    private int lastState = -1;

    // 兜底轮询：只在**推送没连上**时才跑（旧 daemon、或推送通道断开）。
    // 正常情况状态由 StatusStream 主动推过来，App 静止时零唤醒。
    private final Runnable poll = new Runnable() {
        @Override
        public void run() {
            if (!running) return;
            if (!StatusStream.alive()) {
                new Thread(OverlayService.this::updateStatus, "overlay-poll").start();
            }
            ui.postDelayed(this, 30000);
        }
    };

    private final StatusStream.Listener streamListener = line -> {
        if (!running) return;
        if (line == null) {
            // daemon 断开（挂了/在重启）→ 直接显示 OFF，不用等心跳过期
            lastState = -1;
            applyState(StatusIcon.STATE_ERROR, "OFF");
            return;
        }
        boolean rec = "1".equals(StatusStream.field(line, "rec", "0"));
        boolean camOk = "ok".equals(StatusStream.field(line, "cam", "ok"));
        applyState(camOk ? (rec ? StatusIcon.STATE_REC : StatusIcon.STATE_PAUSED)
                : StatusIcon.STATE_ERROR,
                camOk ? (rec ? "REC" : "IDLE") : "ERR");
    };

    @Override
    public void onCreate() {
        super.onCreate();
        if (!Integrity.isValid(this)) {
            Log.w(TAG, "tampered build, overlay disabled");
            // 必须先 startForeground 再停，否则系统判定异常并杀进程
            startForeground(1, buildNotification());
            stopSelf();
            return;
        }
        // 记住"用户启用过悬浮窗"，开机后据此自动恢复
        getSharedPreferences("ui", MODE_PRIVATE).edit().putBoolean("overlay", true).apply();
        startForeground(1, buildNotification());
        addOverlay();
        registerScreenReceiver();
        StatusStream.start(this);
        StatusStream.add(streamListener);
        ui.post(poll);
    }

    private Notification buildNotification() {
        NotificationManager nm = getSystemService(NotificationManager.class);
        if (android.os.Build.VERSION.SDK_INT >= 26) {
            NotificationChannel ch = new NotificationChannel(CHANNEL, "录制悬浮窗",
                    NotificationManager.IMPORTANCE_LOW);
            nm.createNotificationChannel(ch);
        }
        return new Notification.Builder(this, CHANNEL)
                .setContentTitle("四路记录仪")
                .setContentText("悬浮窗运行中")
                .setSmallIcon(android.R.drawable.presence_video_online)
                .build();
    }

    /** 熄屏/亮屏通知录制进程：熄屏时停止录制并释放相机，让 360/倒车影像独占资源 */
    private android.content.BroadcastReceiver screenRx;
    private Boolean lastInteractive = null;      // 上次的屏幕状态
    private boolean screenActionRunning = false; // 正在执行启停，避免重入
    private android.os.PowerManager powerMgr;

    private android.hardware.display.DisplayManager displayMgr;
    private long lastScreenLog = 0;
    private long lastEvsCheck = 0;

    /** 真实屏幕状态：车机熄屏时 isInteractive 仍然是 true，必须看 Display 状态 */
    private boolean isScreenOn() {
        boolean interactive = powerMgr == null || powerMgr.isInteractive();
        int dispState = -1;
        try {
            if (displayMgr == null) {
                displayMgr = (android.hardware.display.DisplayManager)
                        getSystemService(Context.DISPLAY_SERVICE);
            }
            android.view.Display d = displayMgr == null ? null
                    : displayMgr.getDisplay(android.view.Display.DEFAULT_DISPLAY);
            if (d != null) dispState = d.getState();
        } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
        boolean on = interactive;
        if (dispState == android.view.Display.STATE_OFF
                || dispState == android.view.Display.STATE_DOZE
                || dispState == android.view.Display.STATE_DOZE_SUSPEND) {
            on = false;
        }
        if (System.currentTimeMillis() - lastScreenLog > 30000) {
            lastScreenLog = System.currentTimeMillis();
            Log.i(TAG, "screen probe: interactive=" + interactive
                    + " displayState=" + dispState + " -> on=" + on);
        }
        return on;
    }

    /** 用车机电源模式判断是否该启动 EVS 服务（下电时 daemon 会把它停掉） */
    private void ensureEvsServiceOnPower() {
        new Thread(() -> {
            Adb adb = null;
            try {
                adb = new Adb();
                adb.connect();
                adb.ensureRoot();
                String v = adb.exec("cmd car_service get-property-value 2970014a 0");
                boolean powered = v != null && !v.contains("bytes: [0, 0, 0, 0]");
                String name = Installer.evsServiceName(adb);
                String svc = adb.exec("getprop init.svc." + name);
                boolean running = svc != null && svc.contains("running");
                if (powered && !running) {
                    Log.i(TAG, "power on but evs service stopped -> start it");
                    Installer.setEvsService(true);
                }
            } catch (Exception e) {
                Log.w(TAG, "ensureEvsServiceOnPower failed: " + e);
            } finally {
                if (adb != null) adb.close();
            }
        }).start();
    }

    private final Runnable screenPoll = new Runnable() {
        @Override
        public void run() {
            try {
                boolean on = isScreenOn();
                if (lastInteractive == null || lastInteractive != on) {
                    lastInteractive = on;
                    onScreenChanged(on);
                }
            } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
            ui.postDelayed(this, 3000);
            // 录制进程的 20 秒守护已经交给 CoreService（与悬浮窗解耦、开机就起），
            // 这里只负责屏幕状态 -> 启停 EVS 服务。
            if (System.currentTimeMillis() - lastEvsCheck > 10000) {
                lastEvsCheck = System.currentTimeMillis();
                ensureEvsServiceOnPower();
            }
        }
    };

    /** 屏幕状态变化：锁车停机，解锁拉起 */
    private void onScreenChanged(final boolean on) {
        synchronized (this) {
            if (screenActionRunning) return;
            screenActionRunning = true;
        }
        new Thread(() -> {
            try {
                if (!on) {
                    // 熄屏只做一件事：告诉录制进程"让出相机"（它会释放相机、停止录制）。
                    // 千万不要停 daemon、更不要停 EVS 引擎 —— 引擎是 360 和录制的唯一出图源，
                    // 停了 360 立刻黑屏，而且如果厂商备用 HAL 抢到相机会一直黑到重启
                    // （2026-11-20 车友"装完黑屏、重启三次"就是这么来的）。
                    writeScreenState(false);
                } else {
                    writeScreenState(true);
                    Daemon.ensureRunning(OverlayService.this);   // 进程真没了就拉一把
                }
            } finally {
                synchronized (OverlayService.this) {
                    screenActionRunning = false;
                }
            }
        }).start();
    }

    private void registerScreenReceiver() {
        screenRx = new android.content.BroadcastReceiver() {
            @Override
            public void onReceive(android.content.Context ctx, android.content.Intent intent) {
                boolean on = !android.content.Intent.ACTION_SCREEN_OFF.equals(intent.getAction());
                lastInteractive = on;
                onScreenChanged(on);
            }
        };
        android.content.IntentFilter f = new android.content.IntentFilter();
        f.addAction(android.content.Intent.ACTION_SCREEN_ON);
        f.addAction(android.content.Intent.ACTION_SCREEN_OFF);
        registerReceiver(screenRx, f);
        // 车机不一定发 ACTION_SCREEN_OFF，改为主动轮询
        powerMgr = (android.os.PowerManager) getSystemService(Context.POWER_SERVICE);
        ui.postDelayed(screenPoll, 3000);
    }

    private void writeScreenState(boolean on) {
        try {
            java.io.File f = new java.io.File(getExternalFilesDir(null), "screen_state");
            try (java.io.FileOutputStream out = new java.io.FileOutputStream(f, false)) {
                out.write(on ? '1' : '0');
            }
            f.setReadable(true, false);
            Log.i(TAG, "screen_state -> " + (on ? 1 : 0));
        } catch (Exception e) {
            Log.w(TAG, "write screen_state failed: " + e);
        }
    }

    private void addOverlay() {
        wm = (WindowManager) getSystemService(Context.WINDOW_SERVICE);
        int size = (int) (SIZE_DP * getResources().getDisplayMetrics().density);

        dot = new LensView(this);
        dot.setState(StatusIcon.STATE_REC, "REC");

        params = new WindowManager.LayoutParams(size, size,
                WindowManager.LayoutParams.TYPE_APPLICATION_OVERLAY,
                WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE
                        | WindowManager.LayoutParams.FLAG_LAYOUT_NO_LIMITS,
                PixelFormat.TRANSLUCENT);
        params.gravity = Gravity.TOP | Gravity.START;
        // 恢复上次拖到的位置
        params.x = getSharedPreferences("ui", MODE_PRIVATE).getInt("overlay_x", DEFAULT_X);
        params.y = getSharedPreferences("ui", MODE_PRIVATE).getInt("overlay_y", DEFAULT_Y);

        dot.setOnTouchListener(new View.OnTouchListener() {
            private int startX, startY;
            private float downX, downY;
            private boolean dragging;

            @Override
            public boolean onTouch(View v, MotionEvent e) {
                switch (e.getAction()) {
                    case MotionEvent.ACTION_DOWN:
                        startX = params.x;
                        startY = params.y;
                        downX = e.getRawX();
                        downY = e.getRawY();
                        dragging = false;
                        // 长按 0.8 秒复位到默认位置（拖丢了也能找回来）
                        ui.postDelayed(() -> {
                            if (!dragging) {
                                params.x = DEFAULT_X;
                                params.y = DEFAULT_Y;
                                clampPosition();
                                if (dot != null) wm.updateViewLayout(dot, params);
                                savePosition();
                                Toast.makeText(OverlayService.this, "悬浮窗位置已复位",
                                        Toast.LENGTH_SHORT).show();
                            }
                        }, 800);
                        return true;
                    case MotionEvent.ACTION_MOVE:
                        int dx = (int) (e.getRawX() - downX);
                        int dy = (int) (e.getRawY() - downY);
                        if (Math.abs(dx) > 12 || Math.abs(dy) > 12) dragging = true;
                        if (dragging) {
                            params.x = startX + dx;
                            params.y = startY + dy;
                            clampPosition();
                            wm.updateViewLayout(dot, params);
                            savePosition();
                        }
                        return true;
                    case MotionEvent.ACTION_UP:
                        if (!dragging) protectNow();
                        savePosition();
                        return true;
                    case MotionEvent.ACTION_CANCEL:
                        savePosition();
                        return true;
                }
                return false;
            }
        });

        clampPosition();
        try {
            wm.addView(dot, params);
        } catch (Exception e) {
            Log.e(TAG, "add overlay failed", e);
            stopSelf();
        }
    }

    private int minY() {
        int id = getResources().getIdentifier("status_bar_height", "dimen", "android");
        int h = id > 0 ? getResources().getDimensionPixelSize(id) : 0;
        return Math.max(h, (int) (24 * getResources().getDisplayMetrics().density));
    }

    private int maxX() {
        return getResources().getDisplayMetrics().widthPixels - dot.getWidth();
    }

    private int maxY() {
        return getResources().getDisplayMetrics().heightPixels - dot.getHeight();
    }

    /** 把坐标限制在可触摸区域，避免被拖进状态栏/屏幕外抓不回来 */
    private void clampPosition() {
        int s = (int) (SIZE_DP * getResources().getDisplayMetrics().density);
        params.x = Math.max(0, Math.min(params.x, getResources().getDisplayMetrics().widthPixels - s));
        params.y = Math.max(minY(), Math.min(params.y, getResources().getDisplayMetrics().heightPixels - s));
    }

    /** 记住悬浮窗位置，下次启动/开机还在原地 */
    private void savePosition() {
        if (params == null) return;
        getSharedPreferences("ui", MODE_PRIVATE).edit()
                .putInt("overlay_x", params.x)
                .putInt("overlay_y", params.y)
                .apply();
    }

    /** 读录制进程写的心跳文件判断状态（不依赖 App 能否读录像目录） */
    private void updateStatus() {
        long epoch = 0;
        int rec = 0;
        String storage = "";
        File dir = getExternalFilesDir(null);
        File status = dir == null ? null : new File(dir, "status.txt");
        if (status != null && status.exists()) {
            try (java.io.BufferedReader r = new java.io.BufferedReader(new java.io.FileReader(status))) {
                String line;
                while ((line = r.readLine()) != null) {
                    int i = line.indexOf('=');
                    if (i <= 0) continue;
                    String k = line.substring(0, i);
                    String v = line.substring(i + 1);
                    if (k.equals("epoch")) epoch = Long.parseLong(v.trim());
                    else if (k.equals("rec")) rec = Integer.parseInt(v.trim());
                    else if (k.equals("storage")) storage = v.trim();
                }
            } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
        }
        long age = System.currentTimeMillis() / 1000 - epoch;
        if (epoch == 0 || age > 45) {
            // 文件可能是旧的（daemon 写不进这个目录时会降级），改从 HTTP 读一次
            String st = Remote.statusText(this);
            if (st != null) {
                for (String line : st.split("\n")) {
                    int i = line.indexOf('=');
                    if (i <= 0) continue;
                    String kk = line.substring(0, i), v = line.substring(i + 1).trim();
                    if (kk.equals("epoch")) {
                        try { epoch = Long.parseLong(v); } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
                    } else if (kk.equals("rec")) {
                        try { rec = Integer.parseInt(v); } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
                    }
                }
                age = System.currentTimeMillis() / 1000 - epoch;
            }
        }
        int state;
        String text;
        if (epoch == 0 || age > 45) {
            // epoch=0：从来没读到心跳；age>45：心跳过期 = 录制进程没在跑
            // 45 而不是 15：daemon 空闲时心跳已降到 10 秒一次，15 秒会误判成"进程挂了"（车友反馈阻止休眠那次一起改的）
            state = StatusIcon.STATE_ERROR;
            text = "OFF";
        } else if (rec == 0) {
            state = StatusIcon.STATE_PAUSED;
            text = "IDLE";
        } else {
            state = StatusIcon.STATE_REC;
            text = "REC";
        }
        applyState(state, text);
    }

    /** 统一的状态落地：推送和兜底轮询都走这里 */
    private void applyState(int state, String text) {
        if (state != lastState) {
            lastState = state;
            ui.post(() -> {
                if (dot != null) dot.setState(state, text);
            });
        }
    }

    /** 点击：请求录制端保留最近 5 段 */
    private void protectNow() {
        try {
            // 写到 App 私有目录（重装后 UID 变化也能写），daemon 会去这里取
            File dir = getExternalFilesDir(null);
            if (dir == null) dir = Storage.internal();
            dir.mkdirs();
            File req = new File(dir, "protect.req");
            try (FileOutputStream out = new FileOutputStream(req, false)) {
                out.write(String.format(Locale.US, "%d\n", System.currentTimeMillis() / 1000).getBytes());
            }
            Toast.makeText(this, "已标记最近 5 段（含正在录制）为保留", Toast.LENGTH_SHORT).show();
        } catch (Exception e) {
            Log.e(TAG, "protect failed", e);
            Toast.makeText(this, "操作失败：" + e.getMessage(), Toast.LENGTH_SHORT).show();
        }
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId) {
        return START_STICKY;
    }

    @Override
    public void onDestroy() {
        running = false;
        StatusStream.remove(streamListener);
        ui.removeCallbacks(poll);
        if (screenRx != null) {
            try {
                unregisterReceiver(screenRx);
            } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
            screenRx = null;
        }
        if (dot != null && wm != null) {
            try {
                wm.removeView(dot);
            } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
        }
        super.onDestroy();
    }

    @Override
    public IBinder onBind(Intent intent) {
        return null;
    }
}
