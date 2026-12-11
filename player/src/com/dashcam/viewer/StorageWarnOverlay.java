package com.dashcam.viewer;

import android.content.Context;
import android.graphics.Color;
import android.graphics.PixelFormat;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import android.view.Gravity;
import android.view.View;
import android.view.WindowManager;
import android.widget.LinearLayout;
import android.widget.TextView;

/**
 * 内置存储录像警告：系统级悬浮窗（和补盲窗口同一套 WindowManager 方式），
 * 大字、警告色、30 秒倒计时自动关闭。
 */
final class StorageWarnOverlay {

    private static final String TAG = "StorageWarn";
    private static long lastShownMs = 0;
    private static final long COOLDOWN_MS = 10 * 60 * 1000L;   // 10 分钟内不重复弹

    private static Handler ui;
    private static View root;
    private static WindowManager wm;
    private static Runnable ticker;

    private StorageWarnOverlay() {}

    static boolean needed(Context ctx) {
        return !Storage.usbPreferred();
    }

    static void maybeShow(Context ctx) {
        // 必须带 ctx 读配置：不带 ctx 只读内置路径那份，读不到 App 外部目录里的 settings_app.conf，
        // 会把"其实在写 U 盘"误判成"写内置存储"（新装车友会误弹）。
        if (ctx == null || "usb".equals(Storage.preference(ctx))) return;
        long now = System.currentTimeMillis();
        if (now - lastShownMs < COOLDOWN_MS) return;
        lastShownMs = now;
        show(ctx);
    }

    static void show(Context ctx) {
        hide();
        final float d = ctx.getResources().getDisplayMetrics().density;
        ui = new Handler(Looper.getMainLooper());

        LinearLayout card = new LinearLayout(ctx);
        card.setOrientation(LinearLayout.VERTICAL);
        card.setPadding((int) (30 * d), (int) (26 * d), (int) (30 * d), (int) (24 * d));
        card.setGravity(Gravity.CENTER_HORIZONTAL);
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(0xF2151619);
        bg.setCornerRadius(20 * d);
        bg.setStroke((int) (3 * d), 0xFFFFB020);
        card.setBackground(bg);
        card.setElevation(12 * d);

        TextView title = new TextView(ctx);
        title.setText("⚠ 建议改用 U 盘存储");
        title.setTextColor(0xFFFFB020);
        title.setTextSize(30);
        title.setTypeface(title.getTypeface(), Typeface.BOLD);
        title.setGravity(Gravity.CENTER);
        card.addView(title);

        TextView body = new TextView(ctx);
        body.setText("当前录像是写进车机内置存储。\n\n"
                + "内置存储是系统盘，长期高频写入会加速闪存磨损、"
                + "占用系统空间，可能影响车机寿命和流畅度。\n\n"
                + "建议插上 U 盘，在 设置 → 存储位置 里切到「U 盘」。");
        body.setTextColor(0xFFF2F4F8);
        body.setTextSize(20);
        body.setLineSpacing(6 * d, 1f);
        body.setGravity(Gravity.CENTER);
        body.setPadding(0, (int) (16 * d), 0, (int) (18 * d));
        card.addView(body);

        TextView count = new TextView(ctx);
        count.setText("30 秒后自动关闭");
        count.setTextColor(0xFF9AA0AA);
        count.setTextSize(16);
        count.setGravity(Gravity.CENTER);
        card.addView(count);

        TextView ok = new TextView(ctx);
        ok.setText("知道了");
        ok.setTextSize(22);
        ok.setTextColor(0xFFFFFFFF);
        ok.setTypeface(ok.getTypeface(), Typeface.BOLD);
        ok.setGravity(Gravity.CENTER);
        GradientDrawable okBg = new GradientDrawable();
        okBg.setColor(0xFF2F6BFF);
        okBg.setCornerRadius(14 * d);
        ok.setBackground(okBg);
        ok.setPadding((int) (40 * d), (int) (12 * d), (int) (40 * d), (int) (12 * d));
        LinearLayout.LayoutParams okLp = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.WRAP_CONTENT, LinearLayout.LayoutParams.WRAP_CONTENT);
        okLp.topMargin = (int) (16 * d);
        card.addView(ok, okLp);

        WindowManager.LayoutParams lp = new WindowManager.LayoutParams(
                (int) (640 * d), WindowManager.LayoutParams.WRAP_CONTENT,
                Build.VERSION.SDK_INT >= 26
                        ? WindowManager.LayoutParams.TYPE_APPLICATION_OVERLAY
                        : WindowManager.LayoutParams.TYPE_PHONE,
                WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE
                        | WindowManager.LayoutParams.FLAG_LAYOUT_IN_SCREEN,
                PixelFormat.TRANSLUCENT);
        lp.gravity = Gravity.CENTER;

        wm = (WindowManager) ctx.getSystemService(Context.WINDOW_SERVICE);
        if (wm == null) return;
        try {
            wm.addView(card, lp);
            root = card;
        } catch (Throwable e) {
            android.util.Log.w(TAG, "addView failed: " + e);
            root = null;
            return;
        }
        ok.setOnClickListener(v -> hide());

        final int[] left = {30};
        ticker = new Runnable() {
            @Override
            public void run() {
                left[0]--;
                if (left[0] <= 0) {
                    hide();
                    return;
                }
                count.setText(left[0] + " 秒后自动关闭");
                ui.postDelayed(this, 1000);
            }
        };
        ui.postDelayed(ticker, 1000);
        android.util.Log.i(TAG, "storage warning shown");
    }

    static void hide() {
        if (ui != null && ticker != null) ui.removeCallbacks(ticker);
        ticker = null;
        if (root != null && wm != null) {
            try {
                wm.removeView(root);
            } catch (Throwable ignored) {
            }
        }
        root = null;
    }
}
