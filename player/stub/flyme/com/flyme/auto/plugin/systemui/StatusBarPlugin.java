package com.flyme.auto.plugin.systemui;

import android.service.notification.StatusBarNotification;
import android.view.View;

import com.flyme.plugin.Plugin;
import com.flyme.plugin.annotations.ProvidesInterface;

/** 编译期桩：与车机 com.flyme.auto.plugin.systemui.StatusBarPlugin 完全对齐。 */
@ProvidesInterface(action = StatusBarPlugin.ACTION, version = StatusBarPlugin.VERSION)
public interface StatusBarPlugin extends Plugin {
    String ACTION = "com.flyme.auto.plugin.action.PLUGIN_STATUS_BAR";
    int VERSION = 1;

    int getID();

    String getDialogTitle();

    View getDialogView();

    int getDialogWidth();

    int getDialogHeight();

    void setDialogCallback(DialogCallback callback);

    void onStatusIconPosted(StatusBarNotification sbn);

    void onDialogShowed();

    void onDialogDismissed();

    interface DialogCallback {
        void dismissDialog();

        boolean isPanelExpended();

        void updateDialogTitle(String title);

        boolean updateHeightFromAnim(int height);
    }
}
