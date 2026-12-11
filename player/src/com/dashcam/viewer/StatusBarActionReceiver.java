package com.dashcam.viewer;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.widget.Toast;

/** 状态栏面板里「暂停/继续」按钮的落点（PendingIntent 显式指定本组件）。 */
public class StatusBarActionReceiver extends BroadcastReceiver {

    @Override
    public void onReceive(Context context, Intent intent) {
        String cmd = intent == null ? null : intent.getStringExtra("cmd");
        if (!"toggle".equals(cmd)) return;
        final PendingResult pr = goAsync();
        new Thread(() -> {
            try {
                boolean want = !Remote.isRecording(context);
                boolean ok = Remote.setRecording(context, want);
                boolean rec = ok && Remote.isRecording(context);
                StatusBarItem.update(context, rec, StatusBarItem.enabled(context) ? "" : "");
                if (!ok) {
                    Toast.makeText(context, "切换失败（录制进程没在跑？）", Toast.LENGTH_SHORT).show();
                }
            } catch (Throwable ignored) {
            } finally {
                pr.finish();
            }
        }, "statusbar-toggle").start();
    }
}
