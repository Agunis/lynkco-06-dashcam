// videoenc.h — 视频编码的公共定义：**全仓库只有这一份**。
//
// 谁来用：录制编码器（dashcamd.cpp 的 openCodecOnce）、导出合成编码器（expEncOpen）、
// 诊断口 `/ctl encprobe`、以及离线诊断工具 tools/surfacetest.cpp。
//
// 由来（1.4.5 评审待办 3）：以前 AVC 编码器格式在 6 处各写一遍 —— 录制的高级/最小两套、
// 导出的两套、encprobe、tools/surfacetest，而且 surfacetest 把几何和码率写死成自己的数。
// 那种重复最坏的结果不是多打几行代码，而是**诊断口说 OK、实际录制用的却不是那套参数**，
// 比没有诊断更糟。改参数只改这里。
#ifndef DASHCAM_VIDEOENC_H
#define DASHCAM_VIDEOENC_H

#include <media/NdkMediaFormat.h>

namespace videoenc {

// 单路录制通道几何：4 路 1280×800 按 4×1 垂直堆叠成 1280×3200 的全景帧
//（见 dashcamd.cpp 的 CAM_W/CAM_H 与 Sink::deliverFrame）。
constexpr int kChannelW = 1280;
constexpr int kChannelH = 800;

// framework 的 COLOR_Format* 常量
constexpr int kFmtNv12 = 0x15;           // COLOR_FormatYUV420SemiPlanar：我们喂的就是 NV12
constexpr int kFmtSurface = 0x7F000789;  // COLOR_FormatSurface：GPU 转换/零拷贝的入口
constexpr int kFmtUnset = -1;            // 不设颜色格式（让编码器自己挑），诊断时用来对照

// MediaCodecInfo.EncoderCapabilities.BITRATE_MODE_VBR。
// **不要用 CBR(2)**：实测这家厂商的编码器开 CBR 会丢约 5% 的帧（见 NEXT.md 导出章节）。
constexpr int kBitrateModeVbr = 1;

// 建一个 AVC 编码器格式。colorFmt 传 kFmtUnset 表示不设颜色格式；
// vbr 为真时附加 BITRATE_MODE_VBR（高级参数，个别编码器不认，调用方要能退回最小参数）。
// 调用方负责 AMediaFormat_delete()。
inline AMediaFormat* format(int w, int h, int bitrate, int fps, int gopSec, int colorFmt, bool vbr) {
    AMediaFormat* f = AMediaFormat_new();
    if (f == nullptr) return nullptr;
    AMediaFormat_setString(f, AMEDIAFORMAT_KEY_MIME, "video/avc");
    AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_WIDTH, w);
    AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_HEIGHT, h);
    if (colorFmt != kFmtUnset) AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_COLOR_FORMAT, colorFmt);
    AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_BIT_RATE, bitrate);
    AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_FRAME_RATE, fps);
    // 1 秒一个关键帧：拖进度条快，且每个关键帧自带 SPS/PPS
    AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_I_FRAME_INTERVAL, gopSec);
    if (vbr) AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_BITRATE_MODE, kBitrateModeVbr);
    return f;
}

}  // namespace videoenc

#endif  // DASHCAM_VIDEOENC_H
