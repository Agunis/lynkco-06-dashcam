package com.dashcam.viewer;

import android.content.Context;

import java.io.File;

/**
 * 首次安装的默认配置（把 2026-12 调好的补盲视角/码率等固化下来）。
 * 只在配置文件不存在时写入一次，之后以用户/daemon 的值为准。
 */
final class DefaultConfig {

    static final String BODY =
            "bitrate=3000000\n"
            + "blind_size=2\n"
            + "blind_view=2\n"
            + "blind_pitch_l=10\n"
            + "blind_pitch_r=15\n"
            + "blind_roll_l=40\n"
            + "blind_roll_r=-40\n"
            + "blind_yaw_l=-52\n"
            + "blind_yaw_r=37\n"
            + "rec_mode=0\n"
            + "seg=60\n"
            + "max_mb=8000\n"
            + "paused=0\n"
            + "watermark=1\n"
            + "event=0\n"
            + "impact_g=0.5\n"
            + "storage=usb\n"
            + "emerg_pct=20\n"
            + "wm_vi_speed=1\n"
            + "wm_vi_gear=0\n"
            + "wm_vi_batt=0\n"
            + "wm_vi_fuel=0\n"
            + "wm_vi_temp=0\n"
            + "wm_vi_tire=0\n"
            + "blind_ms=3000\n"
            + "auto_tether=1\n";

    private DefaultConfig() {}

    static void ensure(Context ctx) {
        try {
            File f = SettingsPage.confFile(ctx);
            if (f.exists() && f.length() > 0) return;
            ConfWriter.write(f, BODY);
        } catch (Throwable ignored) {
        }
    }
}
