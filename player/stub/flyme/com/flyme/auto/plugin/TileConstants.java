package com.flyme.auto.plugin;

/** 编译期桩：只放我们用的槽位常量（值来自车机 TileConstants.smali）。 */
public final class TileConstants {
    public static final int STATUS_BAR_INVALID_ID = 0x0;
    public static final int STATUS_BAR_NOTIFICATION = 0x9;
    public static final int STATUS_BAR_DVR = 0x20;
    public static final int STATUS_BAR_CAR_PLAY = 0x26;

    private TileConstants() {
    }
}
