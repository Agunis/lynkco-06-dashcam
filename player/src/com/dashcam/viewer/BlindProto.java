// 由 tools/gen-blind-proto.py 从 protocols/blind_proto.json 生成，不要手改。
package com.dashcam.viewer;

/**
 * 补盲流帧头常量（引擎 BlindShare -> App BlindSpotService），小端序。
 * 20 字节：magic / width / height / side / reserved[3] / size / seq。
 */
public final class BlindProto {
    private BlindProto() {}

    /** magic 'DBL1' */
    public static final int MAGIC = 0x314C4244;
    public static final int HEADER_BYTES = 20;

    // side 字段取值
    public static final int SIDE_NONE = 0;  // 无信号（只发心跳，App 收起窗口）
    public static final int SIDE_LEFT = 1;  // 左后
    public static final int SIDE_RIGHT = 2;  // 右后
    public static final int SIDE_BOTH = 3;  // 左右拼接（左在前、右在后）

    // reserved[0]：负载像素格式
    public static final int FORMAT_RGB565 = 0;  // RGB565 像素
    public static final int FORMAT_YUYV = 1;  // YUYV422 原始数据（引擎当前实际发送）

    // 字段在帧头里的字节偏移，解析时不用手写数字
    public static final int OFFSET_MAGIC = 0;
    public static final int OFFSET_WIDTH = 4;
    public static final int OFFSET_HEIGHT = 6;
    public static final int OFFSET_SIDE = 8;
    public static final int OFFSET_RESERVED = 9;
    public static final int OFFSET_SIZE = 12;
    public static final int OFFSET_SEQ = 16;

    /** size=0 表示心跳（没有负载） */
    public static final int SIZE_HEARTBEAT = 0;

}
