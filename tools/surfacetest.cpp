// tools/surfacetest — 验证车机 VPU 编码器是否支持 MediaCodec 输入 Surface（GPU 转换）。
//
// 和 daemon 的 `/ctl encprobe` 是同一件事，但**不需要 daemon 在跑**（daemon 起不来、
// 或者正在装/卸组件的窗口里也能探）。两边共用 recorder/videoenc.h 里的格式定义：
// 以前这个工具把几何/码率写死成自己的一套，最容易出现"诊断说 OK、实际录制用的
// 却不是这套参数"（1.4.5 评审待办 3）。
//
// 已经回答过的结论（2026-12-09 实测，见 docs/drive-track-engine.md 零拷贝一节）：
// 这台车的厂商编码器**支持** Surface 输入，cfg/surface/start 全部 OK。
// 保留它是因为排查"编码器到底能不能吃 Surface"时不该依赖 daemon 活着。
//
// 编译：tools/build-surfacetest.sh（需要 NDK；产物出在 tools/build/，不入库）
// 用法：adb push tools/build/surfacetest /data/local/tmp/ && adb shell /data/local/tmp/surfacetest
#include "../recorder/videoenc.h"
#include <media/NdkMediaCodec.h>
#include <android/native_window.h>
#include <cstdio>
#include <unistd.h>
#include <grp.h>

#define LOG(...) do{ printf(__VA_ARGS__); printf("\n"); fflush(stdout);}while(0)

// 和 daemon 的默认码率一致（g_bitrate 默认 3000000）；只是探能力，这个值不影响结论
static constexpr int kProbeBitrate = 3000000;
static constexpr int kProbeFps = 25;
static constexpr int kProbeGop = 1;

// 建一次编码器并 configure；makeSurface 时再试 createInputSurface/start/dequeue。
// 返回值是 configure 的 media_status_t（-999 = 连编码器都建不出来）。
static int probe(int colorFmt, bool makeSurface, const char* label) {
    AMediaCodec* c = AMediaCodec_createEncoderByType("video/avc");
    if (c == nullptr) { LOG("%s: createEncoderByType failed", label); return -999; }
    AMediaFormat* f = videoenc::format(videoenc::kChannelW, videoenc::kChannelH,
                                       kProbeBitrate, kProbeFps, kProbeGop, colorFmt, false);
    media_status_t st = AMEDIA_ERROR_UNKNOWN;
    if (f != nullptr) {
        st = AMediaCodec_configure(c, f, nullptr, nullptr, AMEDIACODEC_CONFIGURE_FLAG_ENCODE);
        AMediaFormat_delete(f);
    }
    LOG("%s: configure -> %d  [0=OK]", label, (int)st);
    if (st == AMEDIA_OK && makeSurface) {
        ANativeWindow* w = nullptr;
        media_status_t s2 = AMediaCodec_createInputSurface(c, &w);
        LOG("  createInputSurface -> %d (surface=%p)", (int)s2, (void*)w);
        if (s2 == AMEDIA_OK && w != nullptr) {
            media_status_t s3 = AMediaCodec_start(c);
            LOG("  start -> %d", (int)s3);
            if (s3 == AMEDIA_OK) {
                ssize_t idx = AMediaCodec_dequeueInputBuffer(c, 200000);
                LOG("  dequeueInputBuffer -> %zd (-1 = 由 Surface 喂数据，正常)", idx);
                AMediaCodec_stop(c);
            }
            // createInputSurface 的窗口引用归调用方，不 release 就是漏一个
            ANativeWindow_release(w);
        }
    }
    AMediaCodec_delete(c);
    return (int)st;
}

int main() {
    // 复刻 daemon 的附加组：厂商 Hantro 编码器需要 system(1000)/media_rw(1023)
    gid_t g[2] = {1000, 1023};
    setgroups(2, g);
    LOG("== surface test start (groups set) ==");
    probe(videoenc::kFmtUnset, false, "no color-format");
    probe(videoenc::kFmtSurface, true, "color=Surface(0x7F000789)");
    probe(videoenc::kFmtNv12, false, "color=NV12(0x15) [对照]");
    LOG("== done ==");
    return 0;
}
