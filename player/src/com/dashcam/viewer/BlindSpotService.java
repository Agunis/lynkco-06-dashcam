package com.dashcam.viewer;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.Service;
import android.content.Context;
import android.content.Intent;
import android.graphics.Bitmap;
import android.graphics.Color;
import android.graphics.PixelFormat;
import android.graphics.drawable.GradientDrawable;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.os.Handler;
import android.os.IBinder;
import android.os.Looper;
import android.provider.Settings;
import android.util.Log;
import android.view.Gravity;
import android.view.MotionEvent;
import android.view.View;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.FrameLayout;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.Toast;
import android.widget.TextView;

import java.io.DataInputStream;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.concurrent.ArrayBlockingQueue;

/**
 * 转向补盲：打转向灯时，在屏幕角落浮出对应侧摄像头画面。
 *
 * 视频/信号来自引擎 BlindShare 的 abstract socket "dashcam_blind_e"：
 *   帧头布局与常量见 BlindProto（由 protocols/blind_proto.json 生成）
 *   side: 0=无信号（只发心跳，App 隐藏窗口）, 1=左, 2=右, 3=左右拼
 *   payload: w*h*2 字节（reserved[0]=1 时是 YUYV 原始数据，否则 RGB565）
 *
 * 悬浮窗只在 side != 0 时显示；转向灯回正后 300ms 内收起。
 * 窗口可拖动，位置记在 SharedPreferences("ui") 的 blind_x/blind_y。
 */
public class BlindSpotService extends Service {
    private static final String TAG = "DashCamBlind";
    private static final String CHANNEL = "dashcam_blind";
    private static final String SOCKET = "dashcam_blind";
    /** 引擎侧的补盲流（BlindShare）：优先连它，连不上再退回 daemon */
    private static final String SOCKET_ENGINE = "dashcam_blind_e";
    private static int W_DP = 760;   // 运行期按设置项决定
    private static int H_DP = 475;
    private int blindRot = 0;        // 画面方向：0/90/180/270
    private int blindRoll = 0;       // 微调倾角（度，正=逆时针）
    private int lastBw = -1, lastBh = -1, lastRot = -1, lastRoll = 9999;
    private static final int MAX_PAYLOAD = 4 * 1024 * 1024;

    private WindowManager wm;
    private FrameLayout root;
    private BlindGlView glView;
    private TextView label;
    private WindowManager.LayoutParams params;
    private Bitmap bitmap;
    private int bmpW, bmpH;

    private final Handler ui = new Handler(Looper.getMainLooper());
    private volatile boolean running = true;
    private Thread worker;
    private LocalSocket socket;

    // 双缓冲：解码线程读，UI 线程画完归还，避免每帧 new byte[]
    private final ArrayBlockingQueue<byte[]> freeBuffers = new ArrayBlockingQueue<>(3);
    private int visibleSide = 0;
    private volatile int lastSideForUi = 0;
    private volatile long lastFrameMs = 0;
    private byte[] scratch;   // 丢帧时用来对齐 socket 流的临时缓冲
    private int buffersAllocated = 0;   // 已分配的帧缓冲数（上限 3，超了才丢帧）
    private boolean attached = false;
    private volatile boolean hideScheduled = false;
    private long showAt = 0;          // 本次开始显示的时刻（elapsedRealtime）
    /** 最短显示时长（毫秒）：和官方弹窗一致，避免拨一下就消失 */
    private long minShowMs = 3000;
    private final Runnable hideTask = () -> {
        hideScheduled = false;
        // 还在出帧（500ms 内有帧）就不收：以前靠每帧 removeCallbacks 实现，现在改成看时间戳
        if (visibleSide != 0
                && android.os.SystemClock.elapsedRealtime() - lastFrameMs < 500) {
            ui.postDelayed(this.hideTask, 200);
            hideScheduled = true;
            return;
        }
        // 还没到最短显示时间就再等等
        long left = minShowMs - (android.os.SystemClock.elapsedRealtime() - showAt);
        if (left > 0 && visibleSide != 0) {
            ui.postDelayed(this.hideTask, left);
            hideScheduled = true;
            return;
        }
        hideWindow();
        visibleSide = 0;
        lastSideForUi = 0;
        showAt = 0;
    };

    // ---------------- 启停入口 ----------------

    static boolean enabled(Context ctx) {
        return ctx.getSharedPreferences("ui", Context.MODE_PRIVATE)
                .getBoolean("blind", false);   // 默认不勾选：补盲要用户自己去设置里开
    }

    /** 服务是否已经在前台跑着（同一进程内有效） */
    private static volatile boolean fgRunning = false;

    static void apply(Context ctx) {
        boolean on = enabled(ctx);
        Intent svc = new Intent(ctx, BlindSpotService.class);
        try {
            if (on) {
                if (!Settings.canDrawOverlays(ctx)) {
                    Log.w(TAG, "no overlay permission");
                    return;
                }
                // 已经在跑就别再 startForegroundService —— 每次 save() 都调一次的话，
                // onStartCommand 不会再 startForeground，系统会直接判"没调 startForeground"把进程杀掉
                // （RemoteServiceException，2026-11-20 实测：改设置就把设置页崩掉）
                if (!fgRunning) ctx.startForegroundService(svc);
            } else {
                ctx.stopService(svc);
            }
        } catch (Exception e) {
            Log.e(TAG, "apply failed", e);
        }
    }

    // ---------------- Service ----------------

    /** 按设置里的档位决定窗口尺寸（0 迷你 1 中杯 2 大杯 3 超大杯），
     *  再按「画面方向」交换宽高（旋转 90/270 时窗口要竖过来）。 */
    private void applyBlindSize() {
        int idx = getSharedPreferences("ui", MODE_PRIVATE).getInt("blind_size", 2);
        switch (idx) {
            case 0: W_DP = 480; H_DP = 300; break;
            case 1: W_DP = 620; H_DP = 388; break;
            case 3: W_DP = 900; H_DP = 562; break;
            default: W_DP = 760; H_DP = 475; break;
        }
        blindRot = ((getSharedPreferences("ui", MODE_PRIVATE).getInt("blind_rot", 0) % 360) + 360) % 360;
        blindRot = (blindRot / 90) * 90;
        // 画面倾角由 daemon 的 LUT 处理（blind_roll 写进配置），这里不再重复旋转
        blindRoll = 0;
        if (blindRot == 90 || blindRot == 270) {
            int t = W_DP; W_DP = H_DP; H_DP = t;
        }
    }

    @Override
    public void onCreate() {
        super.onCreate();
        applyBlindSize();
        if (!Integrity.isValid(this)) {
            Log.w(TAG, "tampered build, blind spot disabled");
            startForeground(2, buildNotification());
            stopSelf();
            return;
        }
        startForeground(2, buildNotification());
        fgRunning = true;
        minShowMs = getSharedPreferences("ui", MODE_PRIVATE)
                .getInt("blind_min_ms", 3000);
        if (!enabled(this)) {
            stopSelf();
            return;
        }
        if (!Settings.canDrawOverlays(this)) {
            Log.w(TAG, "overlay permission missing, stop");
            stopSelf();
            return;
        }
        addWindow();
        loadLuts();
        worker = new Thread(this::clientLoop, "blind-client");
        worker.start();
    }

    private Notification buildNotification() {
        NotificationManager nm = getSystemService(NotificationManager.class);
        if (android.os.Build.VERSION.SDK_INT >= 26) {
            NotificationChannel ch = new NotificationChannel(CHANNEL, "转向补盲",
                    NotificationManager.IMPORTANCE_MIN);
            ch.setShowBadge(false);
            nm.createNotificationChannel(ch);
        }
        return new Notification.Builder(this, CHANNEL)
                .setContentTitle("四路记录仪")
                .setContentText("转向补盲待命")
                .setSmallIcon(android.R.drawable.presence_video_online)
                .setOngoing(true)
                .build();
    }

    private int dp(int v) {
        return (int) (v * getResources().getDisplayMetrics().density);
    }

    private void addWindow() {
        wm = (WindowManager) getSystemService(Context.WINDOW_SERVICE);

        root = new FrameLayout(this);
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(Color.parseColor("#CC000000"));
        bg.setCornerRadius(dp(10));
        bg.setStroke(dp(2), Color.parseColor("#664A9EFF"));
        root.setBackground(bg);
        root.setPadding(dp(3), dp(3), dp(3), dp(3));

        glView = new BlindGlView(this);
        glView.setPanListener(new BlindGlView.PanListener() {
            @Override
            public void onPan(float dx, float dy, boolean done) {
                glView.renderer().panBy(dx, dy);
                glView.requestRender();
                if (done) commitView();
            }

            @Override
            public void onReset() {
                glView.renderer().setPan(0f, 0f);
                glView.requestRender();
            }
        });
        root.addView(glView, new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT));

        label = new TextView(this);
        label.setTextColor(Color.WHITE);
        label.setTextSize(14);
        label.setGravity(Gravity.CENTER);
        label.setPadding(dp(10), dp(3), dp(10), dp(3));
        GradientDrawable tagBg = new GradientDrawable();
        tagBg.setColor(Color.parseColor("#B3000000"));
        tagBg.setCornerRadius(dp(6));
        label.setBackground(tagBg);
        FrameLayout.LayoutParams lp = new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT, FrameLayout.LayoutParams.WRAP_CONTENT);
        // 放左下角：左上角会挡住主要画面
        lp.gravity = Gravity.BOTTOM | Gravity.START;
        lp.leftMargin = dp(8);
        lp.bottomMargin = dp(8);
        root.addView(label, lp);

        // 隐藏菜单：双击窗口才出现；「调整视角」打开后拖动画面才是改视角
        menu = new LinearLayout(this);
        menu.setOrientation(LinearLayout.HORIZONTAL);
        menu.setGravity(Gravity.CENTER);
        menu.setVisibility(View.GONE);
        GradientDrawable mbg = new GradientDrawable();
        mbg.setColor(0xE61A1B20);
        mbg.setCornerRadius(dp(10));
        menu.setBackground(mbg);
        menu.setPadding(dp(8), dp(6), dp(8), dp(6));

        btnAdjust = new TextView(this);
        btnAdjust.setText("复位视角");
        btnAdjust.setTextSize(13);
        btnAdjust.setTextColor(0xFFFFFFFF);
        btnAdjust.setGravity(Gravity.CENTER);
        GradientDrawable abg = new GradientDrawable();
        abg.setColor(0xFF2F6BFF);
        abg.setCornerRadius(dp(8));
        btnAdjust.setBackground(abg);
        btnAdjust.setPadding(dp(14), dp(8), dp(14), dp(8));
        btnAdjust.setOnClickListener(v -> {
            // 复位视角：把 yaw/pitch 拉回默认（-34/6、34/15）
            new Thread(() -> {
                httpGet(Remote.base(this) + "/ctl?cmd=blind_view_set,side=l,yaw=-34,pitch=6&k="
                        + Remote.token(this));
                httpGet(Remote.base(this) + "/ctl?cmd=blind_view_set,side=r,yaw=37,pitch=15&k="
                        + Remote.token(this));
                ui.post(() -> {
                    glView.renderer().setPan(0f, 0f);
                    glView.requestRender();
                });
                try {
                    Thread.sleep(250);
                } catch (InterruptedException ignored) {
                }
                loadLuts();
            }, "blind-reset").start();
            Toast.makeText(this, "已复位视角", Toast.LENGTH_SHORT).show();
        });
        btnDone = new TextView(this);
        btnDone.setText("完成");
        btnDone.setTextSize(13);
        btnDone.setTextColor(0xFFFFFFFF);
        btnDone.setGravity(Gravity.CENTER);
        GradientDrawable dbg = new GradientDrawable();
        dbg.setColor(0xFF3A3D44);
        dbg.setCornerRadius(dp(8));
        btnDone.setBackground(dbg);
        btnDone.setPadding(dp(14), dp(8), dp(14), dp(8));
        btnDone.setOnClickListener(v -> hideAdjustMenu());
        menu.addView(btnAdjust, new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.WRAP_CONTENT, LinearLayout.LayoutParams.WRAP_CONTENT));
        LinearLayout.LayoutParams mlp2 = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.WRAP_CONTENT, LinearLayout.LayoutParams.WRAP_CONTENT);
        mlp2.setMarginStart(dp(8));
        menu.addView(btnDone, mlp2);

        FrameLayout.LayoutParams mlp = new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT, FrameLayout.LayoutParams.WRAP_CONTENT,
                Gravity.BOTTOM | Gravity.CENTER_HORIZONTAL);
        mlp.bottomMargin = (int) (6 * getResources().getDisplayMetrics().density);
        root.addView(menu, mlp);

        params = new WindowManager.LayoutParams(dp(W_DP), dp(H_DP),
                WindowManager.LayoutParams.TYPE_APPLICATION_OVERLAY,
                WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE
                        | WindowManager.LayoutParams.FLAG_NOT_TOUCH_MODAL,
                PixelFormat.TRANSLUCENT);
        params.gravity = Gravity.TOP | Gravity.START;
        int sw = getResources().getDisplayMetrics().widthPixels;
        int sh = getResources().getDisplayMetrics().heightPixels;
        params.x = getSharedPreferences("ui", MODE_PRIVATE)
                .getInt("blind_x", sw - dp(W_DP) - dp(24));
        params.y = getSharedPreferences("ui", MODE_PRIVATE)
                .getInt("blind_y", sh - dp(H_DP) - dp(96));
        clamp();

        root.setOnTouchListener(new View.OnTouchListener() {
            private int startX, startY;
            private float downX, downY;
            private boolean dragging;
            private long lastTap;
            private long downAt;

            @Override
            public boolean onTouch(View v, MotionEvent e) {
                switch (e.getAction()) {
                    case MotionEvent.ACTION_DOWN:
                        startX = params.x;
                        startY = params.y;
                        downX = e.getRawX();
                        downY = e.getRawY();
                        dragging = false;
                        downAt = android.os.SystemClock.elapsedRealtime();
                        // 双击 -> 显示/隐藏"视角调整"菜单（不再直接复位位置）
                        long now = android.os.SystemClock.elapsedRealtime();
                        if (now - lastTap < 350) {
                            lastTap = 0;
                            toggleAdjustMenu();
                            return true;
                        }
                        lastTap = now;
                        return true;
                    case MotionEvent.ACTION_MOVE:
                        int dx = (int) (e.getRawX() - downX);
                        int dy = (int) (e.getRawY() - downY);
                        if (Math.abs(dx) > 12 || Math.abs(dy) > 12) dragging = true;
                        if (dragging) {
                            params.x = startX + dx;
                            params.y = startY + dy;
                            clamp();
                            wm.updateViewLayout(root, params);
                        }
                        return true;
                    case MotionEvent.ACTION_UP:
                        if (!dragging
                                && android.os.SystemClock.elapsedRealtime() - downAt > 600) {
                            toggleAdjustMenu();     // 长按也能出菜单（双击有时不好按）
                        }
                        if (dragging) savePosition();
                        return true;
                    case MotionEvent.ACTION_CANCEL:
                        if (dragging) savePosition();
                        return true;
                }
                return false;
            }
        });

        // 先不加到 WindowManager：只有收到转向信号才显示，避免透明窗口常驻
    }

    /** 显示/隐藏用 addView/removeView，而不是 setVisibility：悬浮窗的 Surface 不会自己清空 */
    /** 首次显示：先把窗口放到屏幕外预热（不透明），GL 画出第一帧再移到目标位置，
     *  这样既不会黑一下、也不会因为透明而闪出下面的桌面（胎压）。 */
    private void showWindowFaded() {
        if (root == null) return;
        params.flags &= ~WindowManager.LayoutParams.FLAG_NOT_TOUCHABLE;
        if (!attached) {
            premove = true;
            params.alpha = 1f;
            savedX = params.x;
            savedY = params.y;
            params.x = -dp(W_DP) * 2;      // 屏幕外
            params.y = minY();
            if (glView != null) glView.renderer().setOnFirstFrame(this::placeWindow);
            try {
                wm.addView(root, params);
                attached = true;
            } catch (Throwable e) {
                premove = false;
                Log.w(TAG, "overlay addView FAILED", e);
                return;
            }
            ui.postDelayed(this::placeWindow, 400);   // 兜底
        } else {
            params.alpha = 1f;
            if (premove) ui.postDelayed(this::placeWindow, 400);
            try {
                wm.updateViewLayout(root, params);
            } catch (Throwable ignored) {
            }
        }
        shown = true;
    }

    private boolean premove = false;
    private int savedX = 0, savedY = 0;

    /** 把预热阶段的窗口移到最终位置（只做一次） */
    private void placeWindow() {
        ui.post(() -> {
            if (root == null || !attached || !premove) return;
            premove = false;
            params.alpha = 1f;
            params.x = savedX;
            params.y = savedY;
            clamp();
            try {
                wm.updateViewLayout(root, params);
            } catch (Throwable ignored) {
            }
        });
    }

    private boolean shown = false;

    private void fadeIn() {
        ui.post(() -> {
            if (root == null || !attached || params.alpha == 1f) return;
            params.alpha = 1f;
            try {
                wm.updateViewLayout(root, params);
            } catch (Throwable ignored) {
            }
        });
    }

    private void showWindow() {
        if (root == null || wm == null) return;
        if (!attached) {
            try {
                wm.addView(root, params);
                attached = true;
            } catch (Exception e) {
                Log.e(TAG, "add blind window failed", e);
                return;
            }
        }
        if (root.getVisibility() != View.VISIBLE) root.setVisibility(View.VISIBLE);
    }

    private void hideWindow() {
        if (root == null || wm == null || !attached) return;
        // 不 removeView：保留 GLSurfaceView 的 EGL 上下文和贴图，否则再次显示会黑一片
        hideAdjustMenu();
        params.alpha = 0f;
        params.flags |= WindowManager.LayoutParams.FLAG_NOT_TOUCHABLE;
        try {
            wm.updateViewLayout(root, params);
        } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
    }

    private int minY() {
        int id = getResources().getIdentifier("status_bar_height", "dimen", "android");
        int h = id > 0 ? getResources().getDimensionPixelSize(id) : 0;
        return Math.max(h, dp(24));
    }

    private void clamp() {
        int w = dp(W_DP), h = dp(H_DP);
        int sw = getResources().getDisplayMetrics().widthPixels;
        int sh = getResources().getDisplayMetrics().heightPixels;
        params.x = Math.max(0, Math.min(params.x, Math.max(0, sw - w)));
        params.y = Math.max(minY(), Math.min(params.y, Math.max(minY(), sh - h)));
    }

    /** 双击复位：右下角默认位置 */
    private void resetPosition() {
        if (params == null || root == null) return;
        int sw = getResources().getDisplayMetrics().widthPixels;
        int sh = getResources().getDisplayMetrics().heightPixels;
        params.x = sw - dp(W_DP) - dp(24);
        params.y = sh - dp(H_DP) - dp(96);
        clamp();
        wm.updateViewLayout(root, params);
        savePosition();
        android.widget.Toast.makeText(this, "已复位到右下角", android.widget.Toast.LENGTH_SHORT).show();
    }

    private void savePosition() {
        if (params == null) return;
        getSharedPreferences("ui", MODE_PRIVATE).edit()
                .putInt("blind_x", params.x)
                .putInt("blind_y", params.y)
                .apply();
    }

    // ---------------- 收流 ----------------

    private void clientLoop() {
        while (running) {
            try {
                connectAndRead();
            } catch (Exception e) {
                if (running) Log.w(TAG, "blind socket: " + e);
            } finally {
                closeQuietly();
            }
            if (!running) break;
            try {
                Thread.sleep(1000);
            } catch (InterruptedException e) {
                break;
            }
        }
    }

    private void connectAndRead() throws Exception {
        LocalSocket s = new LocalSocket();
        socket = s;
        // 只连引擎的 BlindShare：旧通道（dashcamd 的 @dashcam_blind）已经彻底删除。
        // 以前连不上引擎会退回旧通道，那条路在 daemon 里做逐像素重映射 + RGB565 转换，
        // 单核能吃到 87%、整机 144%，车友反馈的"开补盲偶尔卡死"就是它。
        // 引擎没起来时宁可不显示，也不要退回旧通道。
        s.connect(new LocalSocketAddress(SOCKET_ENGINE, LocalSocketAddress.Namespace.ABSTRACT));
        final boolean fromEngine = true;
        try {
            s.setSoTimeout(5000);   // 5 秒收不到任何包就重连（原来会永久阻塞）
        } catch (Exception ignored) {
        }
        Log.i(TAG, "connected to " + (fromEngine ? "engine BlindShare" : "dashcamd"));
        DataInputStream in = new DataInputStream(s.getInputStream());
        while (running) {
            byte[] head = new byte[BlindProto.HEADER_BYTES];
            in.readFully(head);
            ByteBuffer hb = ByteBuffer.wrap(head).order(ByteOrder.LITTLE_ENDIAN);
            int magic = hb.getInt();
            int w = hb.getShort() & 0xffff;
            int h = hb.getShort() & 0xffff;
            int side = hb.get() & 0xff;
            hb.position(9);
            int fmt = hb.get() & 0xff;      // reserved[0]：1 = YUYV 原始数据
            hb.position(BlindProto.OFFSET_SIZE);  // 跳过 reserved[1..2]
            int size = hb.getInt();
            hb.getInt();  // seq
            if (magic != BlindProto.MAGIC) {
                Log.w(TAG, "bad magic " + Integer.toHexString(magic) + " -> 重连对齐");
                break;
            }
            if (side == 0 || size == 0) {
                // 回正心跳 4Hz 持续来；只在第一次空闲时排一次收起，
                // 否则每次心跳都 removeCallbacks 会把收起无限推迟。
                if (!hideScheduled) {
                    long left = minShowMs - (android.os.SystemClock.elapsedRealtime() - showAt);
                    hideScheduled = true;
                    ui.postDelayed(hideTask, Math.max(300, left));
                }
                continue;
            }
            if (size <= 0 || size > MAX_PAYLOAD) {
                Log.w(TAG, "bad payload size " + size);
                break;
            }
            if (w <= 0 || h <= 0 || size != w * h * 2) {
                Log.w(TAG, "bad frame " + w + "x" + h + " size=" + size);
                break;
            }
            byte[] buf = freeBuffers.poll();
            if (buf != null && buf.length != size) buf = null;   // 分辨率变了，作废
            if (buf == null) {
                // 池子最多同时持有 3 块；用完了说明渲染端还没消费（或刚启动池是空的）——
                // 刚启动这几个必须新分配，否则一帧都渲染不出来
                if (buffersAllocated < 3) {
                    buf = new byte[size];
                    buffersAllocated++;
                } else {
                    if (scratch == null || scratch.length != size) scratch = new byte[size];
                    in.readFully(scratch);
                    continue;
                }
            }
            in.readFully(buf);
            final byte[] frame = buf;
            final int fw = w, fh = h, fside = side;
            final boolean fyuv = (fmt == 1);
            // 关键：每帧不再 post 到主线程。帧直接交给 GL 线程上传/绘制，
            // 主线程只在"切左右路"这类状态变化时干活（避免主线程忙时补盲顿一下）。
            lastFrameMs = android.os.SystemClock.elapsedRealtime();
            if (fside != lastSideForUi) {
                lastSideForUi = fside;
                ui.post(() -> onSideChanged(fside));
            }
            if (glView != null) {
                glView.renderer().submit(frame, fw, fh, fside, fyuv,
                        () -> freeBuffers.offer(frame));   // GL 上传完再归还缓冲
                glView.requestRender();
            } else {
                freeBuffers.offer(frame);
            }
        }
    }

    /** UI 线程：只在左右路切换时做事（标签、边框、显示窗口）；每帧的绘制不经过主线程 */
    private void onSideChanged(int side) {
        if (!running || root == null || glView == null) return;
        if (visibleSide == 0) loadLuts();      // 重新显示时刷新映射表（视角参数可能变了）
        glView.renderer().setPan(panValue(side, 0), panValue(side, 1));
        visibleSide = side;
        showAt = android.os.SystemClock.elapsedRealtime();
        label.setText(side == 1 ? "左后盲区" : (side == 2 ? "右后盲区" : "左右盲区"));
        GradientDrawable bg = (GradientDrawable) root.getBackground();
        bg.setStroke(dp(2), Color.parseColor(
                side == 1 ? "#CC4A9EFF" : (side == 2 ? "#CCFFB020" : "#CC2ECC71")));
        ui.removeCallbacks(hideTask);
        hideScheduled = false;
        showWindowFaded();
    }

    /** LUT 尺寸：App 请求 /blindlut 时指定的输出尺寸，也是缓存校验的长度依据 */
    static final int LUT_W = 760;
    static final int LUT_H = 475;
    /** 缓存协议版本：LUT 生成算法（标定/投影）变了就 +1，旧表自动失效 */
    private static final int LUT_CACHE_VERSION = 1;

    /** 从 daemon 拉 GPU 去畸变映射表（左右各一张，LUT_W×LUT_H RGBA8，去掉 12 字节头） */
    private void loadLuts() {
        new Thread(() -> {
            // 先查本地缓存：LUT 只跟盲区视角参数有关，参数没变就直接用盘上的，
            // 不再让 daemon 重建（一次 350~480ms CPU，反复重建会把系统拖垮）。
            String key = currentBlindKey();
            byte[] cl = readCachedLut("l", key);
            byte[] cr = readCachedLut("r", key);
            if (cl != null && cr != null && glView != null) {
                glView.renderer().setLuts(cl, cr);
                glView.requestRender();
                Log.i(TAG, "blind LUT from cache " + cl.length + "/" + cr.length + " key=" + key);
                return;
            }
            // 失败要重试：以前只拉一次，碰上 daemon 刚重启/忙就因为没 LUT 画出横向杂条，
            // 只有用户去调视角（会重新拉）才恢复。
            for (int attempt = 1; attempt <= 5 && running; attempt++) {
                try {
                    byte[] l = fetchLut("l");
                    byte[] r = fetchLut("r");
                    if (l != null && r != null && glView != null) {
                        glView.renderer().setLuts(l, r);
                        glView.requestRender();
                        writeCachedLut("l", key, l);
                        writeCachedLut("r", key, r);
                        Log.i(TAG, "blind LUT loaded " + l.length + "/" + r.length
                                + " (attempt " + attempt + ") key=" + key);
                        return;
                    }
                } catch (Throwable e) {
                    Log.w(TAG, "loadLuts attempt " + attempt + " failed: " + e);
                }
                try {
                    Thread.sleep(700);
                } catch (InterruptedException ignored) {
                    return;
                }
            }
            Log.w(TAG, "blind LUT unavailable after retries");
        }, "blind-lut").start();
    }

    /**
     * LUT 缓存指纹：取 daemon /status 的 blindlutkey= 行。
     * 这行由 daemon 按 buildBlindLutForApp 的实际入参拼（view/yaw/pitch/roll，左右分开），
     * 所以任何一个视角参数变了指纹都会变。
     * 以前用 blindview= 行做指纹，它只含全局 pitch、不含 per-side pitch/roll，
     * 只纵向调视角时指纹不变，缓存命中旧表 → 调了等于没调。
     * 旧版 daemon 没有这行时返回空串：宁可不缓存，也不能拿旧表顶新参数。
     */
    private String currentBlindKey() {
        try {
            String st = Remote.statusText(this);
            for (String line : st.split("\n")) {
                if (line.startsWith("blindlutkey=")) {
                    return "v" + LUT_CACHE_VERSION + "|" + line.trim();
                }
            }
            Log.i(TAG, "no blindlutkey= in /status (old daemon), LUT disk cache disabled");
        } catch (Throwable ignored) {
        }
        return "";
    }

    private java.io.File lutCacheFile(String side, String ext) {
        return new java.io.File(getFilesDir(), "lut_" + side + "." + ext);
    }

    private byte[] readCachedLut(String side, String key) {
        if (key == null || key.isEmpty()) return null;
        try {
            java.io.File kf = lutCacheFile(side, "key");
            java.io.File bf = lutCacheFile(side, "bin");
            if (!kf.exists() || !bf.exists()) return null;
            String cached = new String(java.nio.file.Files.readAllBytes(kf.toPath()), "UTF-8").trim();
            if (!key.equals(cached)) return null;
            byte[] b = java.nio.file.Files.readAllBytes(bf.toPath());
            return b.length == LUT_W * LUT_H * 4 ? b : null;
        } catch (Throwable e) {
            return null;
        }
    }

    private void writeCachedLut(String side, String key, byte[] data) {
        if (key == null || key.isEmpty() || data == null) return;
        if (data.length != LUT_W * LUT_H * 4) {
            Log.w(TAG, "LUT " + side + " bad size " + data.length + ", not cached");
            return;
        }
        try {
            // 先 bin 后 key，且各自 tmp→rename：key 最后落盘，中途掉电只会得到
            // "key 与 bin 不匹配"从而回源重建，不会出现旧表被当成新参数的表用。
            writeFileAtomic(lutCacheFile(side, "bin"), data);
            writeFileAtomic(lutCacheFile(side, "key"), key.getBytes("UTF-8"));
        } catch (Throwable e) {
            Log.w(TAG, "cache LUT " + side + " failed: " + e);
        }
    }

    private static void writeFileAtomic(java.io.File dst, byte[] data) throws java.io.IOException {
        java.io.File tmp = new java.io.File(dst.getPath() + ".tmp");
        java.nio.file.Files.write(tmp.toPath(), data);
        java.nio.file.Files.move(tmp.toPath(), dst.toPath(),
                java.nio.file.StandardCopyOption.REPLACE_EXISTING);
    }

    private byte[] fetchLut(String side) {
        try {
            java.net.URL u = new java.net.URL(Remote.base(this) + "/blindlut?side=" + side
                    + "&w=" + LUT_W + "&h=" + LUT_H + "&k=" + Remote.token(this));
            java.net.HttpURLConnection c = (java.net.HttpURLConnection) u.openConnection();
            c.setConnectTimeout(2000);
            c.setReadTimeout(10000);
            java.io.ByteArrayOutputStream out = new java.io.ByteArrayOutputStream();
            try (java.io.InputStream in = c.getInputStream()) {
                byte[] buf = new byte[65536];
                int n;
                while ((n = in.read(buf)) > 0) out.write(buf, 0, n);
            }
            byte[] all = out.toByteArray();
            if (all.length < 12 || all[0] != 'B' || all[1] != 'L' || all[2] != 'U' || all[3] != 'T') {
                return null;
            }
            byte[] lut = new byte[all.length - 12];
            System.arraycopy(all, 12, lut, 0, lut.length);
            return lut;
        } catch (Throwable e) {
            Log.w(TAG, "fetchLut(" + side + ") failed: " + e);
            return null;
        }
    }

    /** 把这次的拖动位移换算成 yaw/pitch 增量（真正改视角参数），写 daemon 并持久化 */
    private volatile boolean committing = false;

    private void commitView() {
        if (committing) return;
        final float px = glView.renderer().panX();
        final float py = glView.renderer().panY();
        if (Math.abs(px) < 0.01f && Math.abs(py) < 0.01f) return;
        final int side = visibleSide == 0 ? 1 : visibleSide;
        committing = true;
        new Thread(() -> {
            try {
                java.util.Properties p = readConf();
                String sl = (side == 2) ? "r" : "l";
                int yaw = Integer.parseInt(p.getProperty("blind_yaw_" + sl, side == 2 ? "34" : "-34"));
                int pitch = Integer.parseInt(p.getProperty("blind_pitch_" + sl, "6"));
                // 拖右 -> 视角右转（yaw 减小）；拖下 -> 视角下压（pitch 增大）
                int ny = clampInt(Math.round(yaw - px * 90f), -60, 60);
                int np = clampInt(Math.round(pitch + py * 70f), -60, 60);
                String url = Remote.base(this) + "/ctl?cmd=blind_view_set,side=" + sl
                        + ",yaw=" + ny + ",pitch=" + np + "&k=" + Remote.token(this);
                httpGet(url);
                p.setProperty("blind_yaw_" + sl, String.valueOf(ny));
                p.setProperty("blind_pitch_" + sl, String.valueOf(np));
                writeConf(p);
                ui.post(() -> {
                    glView.renderer().setPan(0f, 0f);
                    glView.requestRender();
                });
                Thread.sleep(250);          // 等 daemon 建好新表
                loadLuts();                 // 重新拉映射表
                Log.i(TAG, "view " + sl + " yaw=" + ny + " pitch=" + np);
            } catch (Throwable e) {
                Log.w(TAG, "commitView: " + e);
            } finally {
                committing = false;
            }
        }, "blind-view").start();
    }

    private static int clampInt(int v, int lo, int hi) {
        return v < lo ? lo : (v > hi ? hi : v);
    }

    private java.io.File confFile() {
        return new java.io.File(getExternalFilesDir(null), "settings_app.conf");
    }

    private java.util.Properties readConf() {
        java.util.Properties p = new java.util.Properties();
        try (java.io.FileInputStream in = new java.io.FileInputStream(confFile())) {
            p.load(in);
        } catch (Throwable ignored) {
        }
        return p;
    }

    private void writeConf(java.util.Properties p) {
        StringBuilder sb = new StringBuilder();
        for (String k : new java.util.TreeSet<>(p.stringPropertyNames())) {
            sb.append(k).append('=').append(p.getProperty(k)).append('\n');
        }
        ConfWriter.write(confFile(), sb.toString());
    }

    private String httpGet(String url) {
        try {
            java.net.HttpURLConnection c = (java.net.HttpURLConnection)
                    new java.net.URL(url).openConnection();
            c.setConnectTimeout(2000);
            c.setReadTimeout(5000);
            java.io.ByteArrayOutputStream o = new java.io.ByteArrayOutputStream();
            try (java.io.InputStream in = c.getInputStream()) {
                byte[] b = new byte[8192];
                int n;
                while ((n = in.read(b)) > 0) o.write(b, 0, n);
            }
            return o.toString("UTF-8");
        } catch (Throwable e) {
            return "";
        }
    }

    private String panKey(int side, int axis) {
        return "blind_pan_" + (side == 2 ? "r" : "l") + (axis == 0 ? "_x" : "_y");
    }

    private float panValue(int side, int axis) {
        return getSharedPreferences("ui", MODE_PRIVATE).getFloat(panKey(side, axis), 0f);
    }

    private void savePan() {
        int s = visibleSide == 0 ? 1 : visibleSide;
        getSharedPreferences("ui", MODE_PRIVATE).edit()
                .putFloat(panKey(s, 0), glView.renderer().panX())
                .putFloat(panKey(s, 1), glView.renderer().panY())
                .apply();
    }

    private LinearLayout menu;
    private TextView btnAdjust, btnDone;

    private void toggleAdjustMenu() {
        if (menu == null) return;
        if (menu.getVisibility() == View.VISIBLE) {
            hideAdjustMenu();
        } else {
            menu.setVisibility(View.VISIBLE);
            glView.setAdjustMode(true);      // 菜单开着 = 拖动改视角
            Toast.makeText(this, "拖动画面调整视角，完成后点「完成」", Toast.LENGTH_SHORT).show();
        }
    }

    private void hideAdjustMenu() {
        if (menu != null) menu.setVisibility(View.GONE);
        if (glView != null) glView.setAdjustMode(false);
    }

    private void closeQuietly() {
        try {
            if (socket != null) socket.close();
        } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
        socket = null;
        ui.post(() -> {
            ui.removeCallbacks(hideTask);
            hideScheduled = false;
            hideWindow();
            visibleSide = 0;
        });
    }

    // ---------------- Service 生命周期 ----------------

    @Override
    public int onStartCommand(Intent intent, int flags, int startId) {
        // 每次 startForegroundService 之后都必须有 startForeground（幂等）
        startForeground(2, buildNotification());
        fgRunning = true;
        minShowMs = getSharedPreferences("ui", MODE_PRIVATE)
                .getInt("blind_min_ms", 3000);
        if (!enabled(this)) {
            stopSelf();
            return START_NOT_STICKY;
        }
        return START_STICKY;
    }

    @Override
    public void onDestroy() {
        fgRunning = false;
        ui.removeCallbacks(hideTask);
        hideScheduled = false;
        try {
            if (socket != null) socket.close();
        } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
        if (worker != null) worker.interrupt();
        if (root != null && wm != null) {
            if (attached) {
                try {
                    wm.removeView(root);
                } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
                attached = false;
            }
            root = null;
        }
        if (bitmap != null) {
            bitmap.recycle();
            bitmap = null;
        }
        super.onDestroy();
    }

    @Override
    public IBinder onBind(Intent intent) {
        return null;
    }
}
