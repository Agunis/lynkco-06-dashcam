package com.dashcam.viewer;

import android.content.Context;
import android.graphics.Color;
import android.graphics.PixelFormat;
import android.graphics.drawable.ColorDrawable;
import android.graphics.drawable.GradientDrawable;
import android.os.Build;
import android.provider.Settings;
import android.view.Gravity;
import android.view.MotionEvent;
import android.view.View;
import android.content.Intent;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.TextView;

/**
 * 状态栏图标点开的二级菜单：一个悬浮小卡片（不打开 App 界面）。
 * 由常驻的 CoreService 持有，点外面/点按钮即关闭。
 */
final class StatusPanelOverlay {

    private static WindowManager wm;
    private static View root;

    private StatusPanelOverlay() {
    }

    static void show(final Context ctx) {
        if (!Settings.canDrawOverlays(ctx)) return;
        final Context app = ctx.getApplicationContext();
        // Remote.isRecording 走 HTTP，不能在主线程（onStartCommand 是主线程）
        new Thread(() -> {
            final boolean rec = Remote.isRecording(app);
            new android.os.Handler(android.os.Looper.getMainLooper()).post(() -> build(app, rec));
        }, "status-panel").start();
    }

    private static void build(Context ctx, boolean rec) {
        hide();
        final float d = ctx.getResources().getDisplayMetrics().density;

        LinearLayout card = new LinearLayout(ctx);
        card.setOrientation(LinearLayout.VERTICAL);
        card.setPadding((int) (28 * d), (int) (24 * d), (int) (28 * d), (int) (24 * d));
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(0xFFE1E7ED);                       // 与 EVCC 面板同色（采样 225,231,237）
        bg.setCornerRadius(10 * d);
        card.setBackground(bg);
        card.setElevation(6 * d);

        // 标题行：四路记录仪
        TextView title = new TextView(ctx);
        title.setText("四路记录仪");
        title.setTextColor(0xFF1A1B20);
        title.setTextSize(20);
        title.setTypeface(title.getTypeface(), android.graphics.Typeface.BOLD);
        card.addView(title);

        // 状态行：圆点 + 录制中/已暂停
        LinearLayout stateRow = new LinearLayout(ctx);
        stateRow.setOrientation(LinearLayout.HORIZONTAL);
        stateRow.setGravity(Gravity.CENTER_VERTICAL);
        stateRow.setPadding(0, (int) (18 * d), 0, 0);
        View dot = new View(ctx);
        GradientDrawable dotBg = new GradientDrawable();
        dotBg.setShape(GradientDrawable.OVAL);
        dotBg.setColor(rec ? 0xFF2ECC71 : 0xFFFFB020);
        dot.setBackground(dotBg);
        LinearLayout.LayoutParams dotLp = new LinearLayout.LayoutParams((int) (10 * d), (int) (10 * d));
        dotLp.setMarginEnd((int) (8 * d));
        stateRow.addView(dot, dotLp);
        TextView state = new TextView(ctx);
        state.setText(rec ? "录制中" : "已暂停");
        state.setTextColor(0xFF1A1B20);
        state.setTextSize(22);
        stateRow.addView(state);
        card.addView(stateRow);

        TextView sub = new TextView(ctx);
        sub.setText("四路记录仪 · 每段 60 秒 · U 盘");
        sub.setTextColor(0xFF7A828C);
        sub.setTextSize(14);
        sub.setPadding(0, (int) (10 * d), 0, (int) (20 * d));
        card.addView(sub);

        // 底部两个按钮：主按钮蓝色实心，次按钮浅灰
        LinearLayout row = new LinearLayout(ctx);
        row.setOrientation(LinearLayout.HORIZONTAL);
        Button b1 = pill(ctx, rec ? "暂停" : "继续", true);
        Button b2 = pill(ctx, "打开APP", false);
        b1.setOnClickListener(v -> {
            hide();
            final Context app = ctx.getApplicationContext();
            new Thread(() -> {
                Remote.setRecording(app, !rec);
                try {
                    Thread.sleep(300);
                } catch (InterruptedException ignored) {
                }
                StatusBarItem.update(app, Remote.isRecording(app)
                        ? StatusBarItem.STATE_REC : StatusBarItem.STATE_PAUSED, "点开可暂停/继续");
            }, "overlay-toggle").start();
        });
        b2.setOnClickListener(v -> {
            hide();
            try {
                Intent it = new Intent(ctx, MainActivity.class)
                        .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_SINGLE_TOP);
                ctx.startActivity(it);
            } catch (Throwable ignored) {
            }
        });
        LinearLayout.LayoutParams lp1 = new LinearLayout.LayoutParams(0, (int) (52 * d), 1f);
        lp1.setMarginEnd((int) (10 * d));
        row.addView(b1, lp1);
        row.addView(b2, new LinearLayout.LayoutParams(0, (int) (52 * d), 1f));
        card.addView(row);

        card.setClickable(true);
        android.widget.FrameLayout scrim = new android.widget.FrameLayout(ctx);
        scrim.setBackgroundColor(0x22000000);
        android.widget.FrameLayout.LayoutParams clp =
                new android.widget.FrameLayout.LayoutParams(
                        (int) (Math.min(460, ctx.getResources().getDisplayMetrics().widthPixels / d - 60) * d), -2);
        clp.gravity = Gravity.TOP | Gravity.START;
        clp.leftMargin = (int) (64 * d);
        clp.topMargin = (int) (85 * d);
        scrim.addView(card, clp);
        scrim.setOnClickListener(v -> hide());

        WindowManager.LayoutParams lp = new WindowManager.LayoutParams(
                WindowManager.LayoutParams.MATCH_PARENT, WindowManager.LayoutParams.MATCH_PARENT,
                Build.VERSION.SDK_INT >= 26
                        ? WindowManager.LayoutParams.TYPE_APPLICATION_OVERLAY
                        : WindowManager.LayoutParams.TYPE_PHONE,
                WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE
                        | WindowManager.LayoutParams.FLAG_WATCH_OUTSIDE_TOUCH
                        | WindowManager.LayoutParams.FLAG_LAYOUT_IN_SCREEN
                        | WindowManager.LayoutParams.FLAG_LAYOUT_NO_LIMITS,
                PixelFormat.TRANSLUCENT);

        wm = (WindowManager) ctx.getSystemService(Context.WINDOW_SERVICE);
        if (wm == null) return;
        try {
            wm.addView(scrim, lp);
            root = scrim;
        } catch (Throwable ignored) {
            root = null;
        }
    }

    private static Button pill(Context ctx, String text, boolean primary) {
        float d = ctx.getResources().getDisplayMetrics().density;
        Button b = new Button(ctx);
        b.setText(text);
        b.setAllCaps(false);
        b.setTextSize(17);
        b.setTextColor(primary ? 0xFFFFFFFF : 0xFF1A1B20);
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(primary ? 0xFF2F6BFF : 0xFFF7F9FB);
        bg.setCornerRadius(10 * d);
        b.setBackground(bg);
        b.setStateListAnimator(null);
        return b;
    }

    static void hide() {
        if (wm != null && root != null) {
            try {
                wm.removeView(root);
            } catch (Throwable ignored) {
            }
        }
        root = null;
    }

    private static Button pill(Context ctx, String text) {
        float d = ctx.getResources().getDisplayMetrics().density;
        Button b = new Button(ctx);
        b.setText(text);
        b.setAllCaps(false);
        b.setTextSize(14);
        b.setTextColor(Color.WHITE);
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(0x33FFFFFF);
        bg.setCornerRadius(20 * d);
        b.setBackground(bg);
        b.setMinHeight((int) (40 * d));
        return b;
    }
}
