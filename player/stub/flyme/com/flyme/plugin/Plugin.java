package com.flyme.plugin;

import android.content.ComponentName;
import android.content.Context;

/** 编译期桩：运行时由车机 SystemUI 插件宿主提供（GeelyAutoSystemUIPlugin.apk）。 */
public interface Plugin {
    int getID();

    default int getVersion() {
        return -1;
    }

    default void onCreate(Context pluginContext, Context appContext) {
    }

    default void onDestroy() {
    }

    default ComponentName getComponentName() {
        Package pkg = getClass().getPackage();
        String p = pkg == null ? "" : pkg.getName();
        return ComponentName.createRelative(p, getClass().getName());
    }
}
