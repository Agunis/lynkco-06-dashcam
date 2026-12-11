// codectell — 探一下 AMediaCodec_createEncoderByType("video/avc") 到底挑了哪个编码器。
//
// 背景：车机上 4 路录制的编码器实际跑在 media.swcodec 进程里（线程名 c2.android.avc.encoder），
// 也就是**软件编码**，而 /vendor/lib64 里明明有 libhantro_omx_videoenc.so。
// 这个小工具复刻 daemon 的创建方式，把拿到的 codec 名字打出来 —— 只读探测，不改任何东西。
//
// 编译：tools/build-codectell.sh   用法：adb push tools/build/codectell /data/local/tmp/ && adb shell /data/local/tmp/codectell
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <grp.h>
#include <unistd.h>

int main(int argc, char** argv) {
    // 复刻 daemon 的附加组：厂商 Hantro 编码器要 system(1000)/media_rw(1023)
    gid_t g[2] = {1000, 1023};
    setgroups(2, g);

    const char* mime = argc > 1 ? argv[1] : "video/avc";
    // 参数里带 '.' 就当作组件名（用来对比厂商硬编 OMX.hantro.video.encoder.avc）
    const bool byName = argc > 1 && strchr(argv[1], '.') != nullptr;
    AMediaCodec* c = byName ? AMediaCodec_createCodecByName(mime)
                            : AMediaCodec_createEncoderByType(mime);
    if (c == nullptr) { printf("create(%s) = null\n", mime); return 1; }
    char* name = nullptr;
    media_status_t st = AMediaCodec_getName(c, &name);
    printf("create(%s) -> %s  (getName=%d)\n", mime, name ? name : "(null)", (int)st);
    if (name) AMediaCodec_releaseName(c, name);

    // 再按 daemon 的参数 configure 一次，顺便看能不能起来（-999 = 没建出来）
    AMediaFormat* f = AMediaFormat_new();
    AMediaFormat_setString(f, AMEDIAFORMAT_KEY_MIME, mime);
    AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_WIDTH, 1280);
    AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_HEIGHT, 800);
    AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_COLOR_FORMAT, 0x15);
    AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_BIT_RATE, 3000000);
    AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_FRAME_RATE, 25);
    AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_I_FRAME_INTERVAL, 1);
    st = AMediaCodec_configure(c, f, nullptr, nullptr, AMEDIACODEC_CONFIGURE_FLAG_ENCODE);
    printf("configure(1280x800 NV12 3Mbps 25fps) -> %d\n", (int)st);
    if (st == AMEDIA_OK) {
        printf("start -> %d\n", (int)AMediaCodec_start(c));
        AMediaCodec_stop(c);
    }
    AMediaFormat_delete(f);
    AMediaCodec_delete(c);
    return 0;
}
