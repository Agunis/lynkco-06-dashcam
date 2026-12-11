package com.dashcam.viewer.plugin;

import android.app.PendingIntent;
import android.app.Service;
import android.content.Context;
import android.content.Intent;
import android.graphics.Color;
import android.graphics.drawable.GradientDrawable;
import android.os.Bundle;
import android.os.IBinder;
import android.service.notification.StatusBarNotification;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.TextView;

import com.flyme.auto.plugin.TileConstants;
import com.flyme.auto.plugin.systemui.StatusBarPlugin;
import com.flyme.plugin.annotations.Requires;

/**
 * 「原生状态栏状态项」的插件端。
 *
 * 注意：这个类**不在我们 App 进程里跑**——车机 SystemUI 的插件宿主
 * （/system/app/GeelyAutoSystemUIPlugin）在启动时按
 * {@code com.flyme.auto.plugin.action.PLUGIN_STATUS_BAR} 扫描到它，
 * 用插件自己的 ClassLoader 实例化，代码运行在 SystemUI 进程内。
 *
 * 因此这里只能做“轻”的事：拿通知 extras 里的状态文本渲染一个小面板；
 * 暂停/截图/打开 App 都交给 App 那边建好的 PendingIntent 去执行。
 */
@Requires(target = StatusBarPlugin.class, version = 1)
public class StatusBarPluginService extends Service implements StatusBarPlugin {

    /** 槽位：STATUS_BAR_DVR（记录仪），值来自车机 TileConstants。 */
    public static final int SLOT_ID = 0x27;   // 必须与 StatusBarItem.SLOT_ID 一致

    private Context ctx;
    private TextView stateView;
    private TextView detailView;
    private Button toggleBtn;
    private PendingIntent piToggle;
    private PendingIntent piOpen;
    private boolean lastRecording = true;
    private String lastDetail = "";

    public StatusBarPluginService() {
    }

    // ---------------- 插件生命周期（由 SystemUI 插件宿主调用） ----------------

    @Override
    public void onCreate(Context pluginContext, Context appContext) {
        this.ctx = pluginContext;
        buildPanel();
        applyState();
    }

    @Override
    public void onDestroy() {
        ctx = null;
    }

    @Override
    public int getID() {
        return SLOT_ID;
    }

    @Override
    public int getVersion() {
        return StatusBarPlugin.VERSION;
    }

    @Override
    public String getDialogTitle() {
        return "四路记录仪";
    }

    @Override
    public View getDialogView() {
        if (stateView == null) buildPanel();
        return stateView == null ? null : (View) stateView.getParent();
    }

    @Override
    public int getDialogWidth() {
        return dip(300);
    }

    @Override
    public int getDialogHeight() {
        return dip(224);
    }

    @Override
    public void setDialogCallback(DialogCallback callback) {
        // 面板不需要主动改标题/高度，留空即可
    }

    @Override
    public void onStatusIconPosted(StatusBarNotification sbn) {
        if (sbn == null) return;
        try {
            Bundle ex = sbn.getNotification().extras;
            if (ex == null) return;
            lastRecording = !"paused".equals(ex.getString("dashcam_state", "rec"));
            String d = ex.getString("dashcam_text", "");
            if (d != null) lastDetail = d;
            piToggle = ex.getParcelable("dashcam_pi_toggle");
            piOpen = ex.getParcelable("dashcam_pi_open");
            android.util.Log.i("DashCamSB", "onStatusIconPosted toggle=" + piToggle
                    + " open=" + piOpen + " state=" + lastRecording);
            applyState();
        } catch (Throwable ignored) {
        }
    }

    @Override
    public void onDialogShowed() {
        applyState();
    }

    @Override
    public void onDialogDismissed() {
    }

    @Override
    public IBinder onBind(Intent intent) {
        return null;
    }

    // ---------------- 面板 ----------------

    private void buildPanel() {
        if (ctx == null || stateView != null) return;
        LinearLayout root = new LinearLayout(ctx);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setPadding(dip(18), dip(16), dip(18), dip(14));
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(Color.parseColor("#F21A1B20"));
        bg.setCornerRadius(dip(14));
        root.setBackground(bg);

        stateView = new TextView(ctx);
        stateView.setTextColor(Color.WHITE);
        stateView.setTextSize(TypedValue.COMPLEX_UNIT_SP, 22);
        stateView.setPadding(0, dip(6), 0, 0);
        root.addView(stateView);

        detailView = new TextView(ctx);
        detailView.setTextColor(Color.parseColor("#8AFFFFFF"));
        detailView.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        detailView.setPadding(0, dip(4), 0, dip(12));
        root.addView(detailView);

        LinearLayout row = new LinearLayout(ctx);
        row.setOrientation(LinearLayout.HORIZONTAL);
        toggleBtn = pillButton("暂停");
        Button openBtn = pillButton("打开 App");
        toggleBtn.setOnClickListener(v -> fire(piToggle));
        openBtn.setOnClickListener(v -> fire(piOpen));
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(0,
                ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        lp.setMarginEnd(dip(8));
        row.addView(toggleBtn, lp);
        row.addView(openBtn, new LinearLayout.LayoutParams(0,
                ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        root.addView(row);
    }

    private Button pillButton(String text) {
        Button b = new Button(ctx);
        b.setText(text);
        b.setAllCaps(false);
        b.setTextSize(TypedValue.COMPLEX_UNIT_SP, 14);
        b.setTextColor(Color.WHITE);
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(Color.parseColor("#33FFFFFF"));
        bg.setCornerRadius(dip(20));
        b.setBackground(bg);
        b.setMinHeight(dip(40));
        return b;
    }

    private void applyState() {
        final TextView sv = stateView;
        final TextView dv = detailView;
        final Button tb = toggleBtn;
        if (sv == null) return;
        sv.post(() -> {
            sv.setText(lastRecording ? "录制中" : "已暂停");
            sv.setTextColor(lastRecording ? Color.parseColor("#7CE38B") : Color.parseColor("#FFB86B"));
            if (dv != null) dv.setText(lastDetail);
            if (tb != null) tb.setText(lastRecording ? "暂停" : "继续");
        });
    }

    private void fire(PendingIntent pi) {
        android.util.Log.i("DashCamSB", "fire pi=" + pi);
        if (pi == null) return;
        try {
            pi.send();
            android.util.Log.i("DashCamSB", "pi sent");
        } catch (Throwable t) {
            android.util.Log.w("DashCamSB", "pi send failed", t);
        }
    }

    private int dip(int dp) {
        float d = ctx == null ? 2f : ctx.getResources().getDisplayMetrics().density;
        return Math.round(dp * d);
    }
}
