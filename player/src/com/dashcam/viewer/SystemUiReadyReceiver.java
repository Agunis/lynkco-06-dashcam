package com.dashcam.viewer;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;

/** SystemUI 重启/开机就绪：状态栏状态项要立刻补发一次（宿主不会重读旧通知）。 */
public class SystemUiReadyReceiver extends BroadcastReceiver {

    @Override
    public void onReceive(Context context, Intent intent) {
        final PendingResult pr = goAsync();
        new Thread(() -> {
            try {
                if (!StatusBarItem.enabled(context)) return;
                String st = Remote.statusText(context);
                if (st != null) {
                    StatusBarItem.forceUpdate(context, StatusBarItem.stateFromStatus(st),
                            "点开可暂停/继续");
                }
            } catch (Throwable ignored) {
            } finally {
                pr.finish();
            }
        }, "sysui-ready").start();
    }
}
