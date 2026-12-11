// dashcamd.cpp — 四路行车记录仪守护进程
//
// 数据流：
//   EVS(代理多播) → 1280x3200 行交错拼接帧
//     → 按 cam 拆成 4 路 1280x800（cam0=后 cam1=右 cam2=左 cam3=前）
//     → YUYV 转 NV12
//     → 4 × MediaCodec 硬件编码 (OMX.hantro, H.264)
//     → /sdcard/DashCam/YYYYMMDD_HHMMSS_<cam>_<seg>.h264
//     → 分段 + 存储上限滚动删除
//
// 用法：
//   dashcamd [--dir=/sdcard/DashCam] [--seg=60] [--max-mb=2000] [--camera=avm]
#include <dirent.h>
#include <fcntl.h>
#include <sys/file.h>
#include <log/log.h>

// ---- 自带日志文件 ----------------------------------------------------------
// 诊断包里抓不到 logcat（daemon 的 SELinux 域不允许执行 logcat：'logcat: inaccessible or
// not found'），排障时只有 /status。这里把 ALOG* 同时写一份到 /data/local/tmp/dashcamd.log，
// 诊断包直接带上，不依赖 logcat。500KB 滚动一份 .1。
#include <cstdarg>
static FILE* g_dlog = nullptr;
static int g_dlogCount = 0;
static pthread_mutex_t g_dlogMu = PTHREAD_MUTEX_INITIALIZER;
static void dlogRotate() {
    if (g_dlog) { fclose(g_dlog); g_dlog = nullptr; }
    rename("/data/local/tmp/dashcamd.log", "/data/local/tmp/dashcamd.log.1");
}
static void dlogWrite(const char* lvl, const char* fmt, ...) {
    pthread_mutex_lock(&g_dlogMu);
    if (g_dlog == nullptr) g_dlog = fopen("/data/local/tmp/dashcamd.log", "a");
    if (g_dlog != nullptr) {
        if (++g_dlogCount % 256 == 0) {
            long sz = ftell(g_dlog);
            if (sz > 500 * 1024) dlogRotate();
            if (g_dlog == nullptr) g_dlog = fopen("/data/local/tmp/dashcamd.log", "a");
        }
        if (g_dlog != nullptr) {
            struct timespec ts = {};
            clock_gettime(CLOCK_REALTIME, &ts);
            struct tm tmv = {};
            time_t sec = ts.tv_sec;
            localtime_r(&sec, &tmv);
            fprintf(g_dlog, "%02d-%02d %02d:%02d:%02d.%03d %s ",
                    tmv.tm_mon + 1, tmv.tm_mday, tmv.tm_hour, tmv.tm_min, tmv.tm_sec,
                    (int)(ts.tv_nsec / 1000000), lvl);
            va_list ap;
            va_start(ap, fmt);
            vfprintf(g_dlog, fmt, ap);
            va_end(ap);
            fputc('\n', g_dlog);
            if (g_dlogCount % 8 == 0) fflush(g_dlog);
        }
    }
    pthread_mutex_unlock(&g_dlogMu);
}
#undef ALOGI
#undef ALOGW
#undef ALOGE
#define ALOGI(...) do { __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__); dlogWrite("I", __VA_ARGS__); } while (0)
#define ALOGW(...) do { __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__); dlogWrite("W", __VA_ARGS__); } while (0)
#define ALOGE(...) do { __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__); dlogWrite("E", __VA_ARGS__); } while (0)

#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>
#include <android/native_window.h>   // ANativeWindow_release（encprobe 释放输入 Surface）
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <linux/input.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/statvfs.h>
#include <sys/system_properties.h>
#include <ifaddrs.h>
#include <net/if.h>
#include "qrcodegen.h"
#include "fmp4writer.h"
#include "videoenc.h"
#include "initsvc.h"
#include "sysprobe.h"
#include <csignal>
#include <sys/socket.h>
#include <poll.h>
#include <sys/un.h>

#include <android/hardware/automotive/evs/1.0/IEvsCamera.h>
#include <android/hardware/automotive/evs/1.0/IEvsCameraStream.h>
#include <android/hardware/automotive/evs/1.0/IEvsEnumerator.h>
#include <hidl/HidlTransportSupport.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <ctime>
#include <sys/resource.h>
#include <dirent.h>
#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif
#include <cstdlib>
#include <cmath>
#include <chrono>
#include <cstdio>
#include <cerrno>
#include <cstring>
#include <string>
#include <set>
#include <vector>

#include "watermark.h"

using android::hardware::configureRpcThreadpool;
using android::hardware::Void;
using namespace android::hardware::automotive::evs::V1_0;

// 构建版本：由 build.sh 传入（-DDASHCAM_VER="3.3"），App 据此判断
// 车机上跑的是不是 APK 里这一版（旧版没有 ver= 字段，也能被识别出来）
#ifndef DASHCAM_VER
#define DASHCAM_VER "dev"
#endif

#define NCH 4
#define CAM_W 1280
#define CAM_H 3200
// 单路几何只在 videoenc.h 一处（诊断工具 tools/surfacetest 也用同一份）
constexpr int CH_W = videoenc::kChannelW;
constexpr int CH_H = videoenc::kChannelH;
#define CH_FRAME_BYTES (CH_W * CH_H * 3 / 2)

// 实测映射：cam0=后、cam1=右、cam2=左、cam3=前
static const char* kNames[NCH] = {"rear", "right", "left", "front"};

// 相机引擎的服务名/起停见 recorder/initsvc.h（原来这里的 evsService() 和 19 处
// `setprop ctl.*` 字符串拼接都收到那边了）。


struct Encoder {
    std::string name;        // 通道名（front/left/rear/right），仅用于日志
    AMediaCodec* codec = nullptr;
    FILE* fp = nullptr;
    std::string path;
    int64_t lastOutNs = 0;   // 上次真正写出码流的时间
    uint64_t fed = 0;        // 已送入帧数
    uint64_t attempts = 0;   // 到达该通道的帧次数（含失败）
    int64_t lastFixNs = 0;   // 上次尝试修复的时间
    int segNo = 0;
    long long ptsUs = 0;
    uint64_t frames = 0;
    int64_t softRetryAfterNs = 0;   // 软编超上限时，这一路什么时候再尝试要硬编
};

static Encoder g_enc[NCH];

// 每路编码器当前是不是软件编码（c2.android），以及软编路数。
// 为什么需要：4 路 1280×800@25 用软编要 2.5~3 个核，会把车机 UI 拖到 ANR
//（2026-12-10 实车：App 主线程 epoll_wait 空转却 5 秒抢不到 CPU 被判 ANR）。
// 所以 ① 一有通道掉软编就整体复位一次硬编；② 复位后还不行，最多只允许 kMaxSoftChannels 路软编，
// 其余通道宁可不录，也不能把整机拖死。
static constexpr int kMaxSoftChannels = 2;
static std::atomic<bool> g_encSoft[NCH];
static std::atomic<int> g_encSoftCount{0};

static void noteEncSoft(int i, bool soft) {
    if (i < 0 || i >= NCH) return;
    g_encSoft[i].store(soft);
    int n = 0;
    for (int k = 0; k < NCH; k++) if (g_encSoft[k].load()) n++;
    g_encSoftCount.store(n);
}

// 正式录制默认写 fMP4（H.264 码流不变）。
// 回滚：创建 /data/local/tmp/dashcam_legacy_h264 后重启 dashcamd，恢复裸 .h264。
static bool g_fmp4Enabled = true;
static bool g_legacyH264 = false;
static fmp4::Writer g_fmp4[NCH];
static std::string g_fmp4Path[NCH];
static uint8_t g_csd[NCH][2][128];
static size_t g_csdLen[NCH][2];
static std::string g_dir = "/data/media/0/DashCam";
static std::string g_internalDir = "/data/media/0/DashCam";
static std::string g_storagePref = "internal";  // internal | usb
static std::string g_emergDir;                  // 紧急录像目录
static std::atomic<int> g_emergPct{20};         // 紧急录像占总配额的百分比（10~80，实车默认 20%）
static std::set<std::string> g_emergencySegs;   // 需要/已经转存到紧急目录的分段
static int g_segSec = 60;
// 停车录制时长（小时）。0 = 关闭停车录制：熄屏/停车就停录并释放相机（车机能睡）。
// >0 = 停车后继续录这么久再停。半年前的行为是"停车一直录"，车友反馈「阻止休眠」就是它。
static std::atomic<double> g_parkHours{0.0};
static std::atomic<int64_t> g_parkSinceMs{0};   // 进入停车状态的墙钟毫秒；0 = 没在停车
static int g_bitrate = 3000000;
static long long g_maxBytes = 8000LL * 1024 * 1024;
static std::chrono::steady_clock::time_point g_segStart;
static std::atomic<uint64_t> g_totalFrames{0};
static std::atomic<bool> g_paused{false};
// 导出期间临时让出硬件编解码器（录像暂停，导出完成后自动恢复）
static std::atomic<bool> g_exportHold{false};
// 远程「暂停/继续」的运行时覆盖：-1 = 不干预，0 = 强制继续，1 = 强制暂停。
// 只写配置文件不够 —— App 也会写同一个文件（paused=0），会互相覆盖。
static std::atomic<int> g_pauseOverride{-1};
static std::atomic<bool> g_effPaused{false};
static std::atomic<bool> g_startupProbe{true};  // 开机阶段：确认首帧真的进来了   // 实际是否在暂停（含手动/D挡）
static std::atomic<int> g_recMode{0};      // 0=自动 1=手动 2=D挡触发

// D 挡闩锁：进过 D 挡就一直录（不停），直到下电 / 进程重启（=下次上电）
static std::atomic<int> g_writeFail{0};    // 最近一次写盘是否失败（编码线程置位，主循环消费）
static std::atomic<int> g_writeFailSeen{0};// 本次开机是否出现过写盘失败（给心跳用）
static std::atomic<long long> g_diskFree{-1};   // 录制目录所在盘剩余字节，-1=未知
static std::atomic<long long> g_diskTotal{-1};  // 总字节
static std::string g_recOnPath;            // 手动模式的"开始录制"标记文件
static std::atomic<bool> g_watermark{true};
static std::atomic<bool> g_eventEnabled{true};

// 事件标记：G-sensor 检测到撞击 -> 写 <prefix>.event，循环删除时跳过
static std::string g_curPrefix, g_prevPrefix;
static std::atomic<bool> g_impactPending{false};
static std::atomic<float> g_impactMag{0};
static std::atomic<float> g_impactPeak{0};   // 最近一分钟的最大动态增量（便于调阈值）
static std::atomic<float> g_impactThreshold{0.30f};  // 动态增量 g（已扣除 1g 重力）
static std::atomic<bool> g_sensorRun{true};

// ---- 在线预览（abstract unix socket，5fps 四路小图）----
struct HlsSeg { std::vector<uint8_t> data; uint32_t seq; int64_t durMs; };
struct HlsChan {
    std::mutex mu;
    std::deque<HlsSeg> segs;
    std::vector<uint8_t> cur;
    uint32_t nextSeq = 1;
    int64_t curStartMs = 0;
    int64_t lastMs = 0;
    uint8_t ccPat = 0, ccPmt = 0;
    std::vector<uint8_t> pending;   // 只有 SPS/PPS 的缓冲，攒着拼到下一个 slice 上
};
static HlsChan g_hls[NCH];
static uint8_t g_esCc[NCH] = {0, 0, 0, 0};
static std::atomic<int64_t> g_hlsLastReqMs{0};   // 最近一次有人请求 HLS 的时间

#define PREVIEW_W 320
#define PREVIEW_H 200
#define PREVIEW_MAGIC 0x31505644  // 'DVP1'
struct PreviewHeader {
    uint32_t magic;
    uint16_t width;
    uint16_t height;
    uint8_t channels;
    uint8_t reserved[3];
    uint32_t size;  // 每路字节数
};
static std::atomic<int> g_previewClient{-1};

// ---- 转向补盲：打灯时把对应侧摄像头推给 App 悬浮窗（abstract unix socket）----
// 信号源：车机 VHAL 厂商属性 INFO_ID_BCM_TurnLeverSts (0x2970024d)
//   0=回正 1=左 2=右（实车 2026-11-14 采样确认，bytes 为大端 [0,0,0,N]）
// 补盲窗口档位：0 迷你 1 中杯 2 大杯 3 超大杯（与 App 的 blind_size 对应）
static std::atomic<int> g_blindSize{2};
// 补盲几何矫正（1.3.0）：0=原图鱼眼 1=标准 95° 2=广角 125°（超出镜头有效圆会自动收窄）
// yaw/pitch 是虚拟相机相对物理相机的转角（度），负 pitch = 抬头
static std::atomic<int> g_blindView{0};   // 0=原图(鱼眼,默认) 1=标准 95° 2=广角 125°
// 左右摄像头是镜像安装的：同一个"朝后看"，右边是 +40°、左边是 -40°（实车 2026-11-17 试出来）
static std::atomic<int> g_blindYawL{-35};
static std::atomic<int> g_blindYawR{35};
static std::atomic<int> g_blindPitch{6};
static std::atomic<int> g_blindFov{0};
static std::atomic<int> g_blindLutDirty{0};
static std::atomic<int> g_blindViewL{-1};   // -1=跟随 blind_view
static std::atomic<int> g_blindViewR{-1};   // 0=按 view 自动（125/95），否则用指定水平视场角
static std::atomic<int> g_blindPitchL{-1000};  // -1000 = 跟随 g_blindPitch
static std::atomic<int> g_blindPitchR{-1000};
static std::atomic<int> g_blindRollL{40};  // 左路画面倾角（度，正=逆时针）
static std::atomic<int> g_blindRollR{-40}; // 右路画面倾角
static void blindDims(int idx, int& w, int& h) {
    switch (idx) {
        case 0: w = 480; h = 300; break;
        case 1: w = 620; h = 388; break;
        case 3: w = 900; h = 562; break;
        default: w = 760; h = 475; break;
    }
}
struct BlindHeader {
    uint32_t magic;
    uint16_t width;
    uint16_t height;
    uint8_t side;         // 0=无 1=左 2=右
    uint8_t reserved[3];
    uint32_t size;        // RGB565 字节数，0 表示心跳/无信号
    uint32_t seq;
};  // 固定 20 字节
static std::atomic<int64_t> g_lastFrameNs{0};   // 最后一帧时间（看门狗用）
static std::atomic<int> g_turnSide{0};
static std::atomic<int> g_reverse{0};   // 1 = R 档
static std::atomic<int> g_forceDual{0}; // 1 = 强制左右双路（360 弹出时由 App 打开）
static std::atomic<int> g_blindSimSide{-1};   // 调试：-1=跟随转向灯，0/1/2/3=强制侧位
static std::atomic<int64_t> g_blindSimSetNs{0};   // 调试侧位的设置时刻（10 分钟自动失效）
static std::string g_usbFail;   // U 盘不可写的原因（诊断用）      // 0 none / 1 left / 2 right
static std::atomic<int> g_blindHoldMs{3000};  // 回正后继续推画面多久（=App 的最短显示）
static std::atomic<bool> g_autoTether{false};   // 有移动网络时自动开热点
static std::atomic<bool> g_blindRun{true};
static std::atomic<bool> g_hudRun{true};
static std::atomic<uint32_t> g_blindSeq{0};
static int64_t g_lastBlindNs = 0;

// ---- 本地 HTTP 文件服务（给 App 读 U 盘录像，127.0.0.1:8765）----
static std::atomic<bool> g_httpRun{true};
#define HTTP_PORT 8765
static std::atomic<int> g_httpPort{0};   // 实际监听端口
static std::string g_token;              // 手机访问用的令牌
static std::atomic<bool> g_previewRun{true};
static int64_t g_lastPreviewNs = 0;
static int64_t g_lastEventNs = 0;
static int64_t g_segStartNs = 0;
static std::atomic<bool> g_thumbPending{false};
static std::unique_ptr<Watermark> g_wm[NCH];

// 配置文件由 App 写（普通应用），daemon 读；改码率/段长会重启当前分段
static std::string g_confPath;
static int64_t g_confMtime = 0;
static int64_t g_lastConfCheck = 0;
static std::atomic<int> g_dropped{0};
static std::atomic<int64_t> g_cvtNs{0};
static std::atomic<bool> g_forceNewSegment{false};   // 换存储后强制开新段
// 厂商渲染器自愈触发次数。vendorRenderWatchdog 已删除，自愈不再发生，此值恒为 0；
// 字段保留是因为 /status 的 selfheal= 仍被 feishu-bot（dashcam.go）和
// tools/monitor_run.py 解析，删掉会打断监控脚本的字段契约。
static std::atomic<int> g_selfHealCount{0};

// 零拷贝：deliverFrame 只把厂商 buffer 入队（不 mmap、不 memcpy），
// 编码线程拿 buffer 直接转 NV12，用完再 doneWithFrame。
// 以前每帧在投递线程上 mmap+memcpy+munmap 8.19MB，既堵住 360 送帧又吃掉 ~900MB/s 带宽。
// 槽位容量由两条不变量定，改 SLOTS 必须两条一起复算，单看帧率会踩坑：
//   1) 在途时长 slots × 40ms 必须 < 引擎 hub 的 300ms 强制回收线；
//   2) 引擎池 10 个 buffer 要同时装下 slots + 厂商(2~3) + 采集(1)。
// 8 槽 = 320ms 越过回收线，且 8+3+1=12 > 10 → 实测 forced 回收、相机被饿死。
// 5 槽 = 200ms 池子最宽松，但 60s 切段边界要丢 5 帧（200ms）。
// 6 槽 = 240ms，6+3+1=10 正好占满池子，实测 pool free=6 inflight=4 不会 forced，
// 边界只丢 2 帧（80ms）。所以取 6，不是 5。
#define SLOTS 6
struct QueuedFrame {
    int slot = -1;
    android::hardware::automotive::evs::V1_0::BufferDesc desc;
    android::sp<IEvsCamera> cam;
    int64_t ptsUs = 0;
    int64_t enqueueNs = 0;
};
// 缓存的帧槽位（拷贝到普通内存后做转换，厂商 buffer 是 DMA 内存，CPU 逐像素读极慢）
static uint8_t* g_slotBuf[SLOTS] = {nullptr};
static size_t g_slotSize = 0;
// 由 SLOTS 生成，别再手写数字（改 SLOTS 时漏改这里会让越界槽位被发出去）
static std::vector<int> g_freeSlots = [] {
    std::vector<int> v;
    v.reserve(SLOTS);
    for (int i = 0; i < SLOTS; i++) v.push_back(i);
    return v;
}();
static std::mutex g_slotMu;
static std::deque<QueuedFrame> g_queue;
static std::mutex g_qmutex;
static std::condition_variable g_qcv;
static std::atomic<bool> g_running{true};
static uint64_t g_captureSeq = 0;

static std::string nowStamp() {
    time_t t = time(nullptr);
    struct tm tmv;
    localtime_r(&t, &tmv);
    char buf[32];
    strftime(buf, sizeof(buf), "%Y%m%d_%H%M%S", &tmv);
    return buf;
}

static void openSegment();

// 给 App 的 GPU 去畸变用：构建指定相机的映射表并编码成 RGBA8（x/y 各 16 位）
static int blindViewFor(int camIdx) {
    int v = (camIdx == 2) ? g_blindViewL.load() : (camIdx == 1 ? g_blindViewR.load() : -1);
    return (v < 0) ? g_blindView.load() : v;
}

static int blindPitchFor(int camIdx) {
    int v = (camIdx == 2) ? g_blindPitchL.load() : (camIdx == 1 ? g_blindPitchR.load() : -1000);
    return (v == -1000) ? g_blindPitch.load() : v;
}

static bool buildBlindLutForApp(int camIdx, int w, int h, int view, int yawDeg, int pitchDeg,
                                int rollDeg, std::vector<uint8_t>& out, int& outW, int& outH);

// CLOCK_BOOTTIME 包含待机时间，用来判断"刚从锁车待机中唤醒"
static int64_t bootNs() {
    struct timespec ts{};
    clock_gettime(CLOCK_BOOTTIME, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static std::atomic<int64_t> g_wakeHoldoffUntilMs{0};   // 唤醒后一段时间内不碰相机
static std::atomic<int64_t> g_powerOffSeenNs{0};      // 看到下电的时刻
static std::atomic<int> g_powerMode{-1};              // VHAL INFO_ID_POWER_MODE
static std::atomic<int> g_gearValue{-1};              // VHAL 推送的档位（-1 未知；2=R）
static std::atomic<int> g_rearMirror{1};               // 1=后路水平镜像（默认开）
static std::atomic<float> g_viSpeed{-1};    // km/h
static std::atomic<bool>  g_speedIsMsPerSec{false};  // PERF_VEHICLE_SPEED 是否是 m/s（默认按厂商口径 km/h）
static std::atomic<float> g_viSpeedRaw{-1};         // 原始读数，便于对照仪表
static std::atomic<int>   g_viGear{-1};     // 1=N 2=R 4=P 8=D
static std::atomic<float> g_viBatt{-1};     // %
static std::atomic<float> g_viFuel{-1};     // L
static std::atomic<float> g_viCabT{-100};   // 车内温度 ℃
static std::atomic<float> g_viTire[4];      // 左前/右前/左后/右后 bar
static std::atomic<bool>  g_viEnabled{true};
static std::atomic<bool> g_wmSpeed{true}, g_wmGear{false}, g_wmBatt{false},
        g_wmFuel{false}, g_wmTemp{false}, g_wmTire{false};   // 默认只烧车速

static std::atomic<float> g_speedKmh{0.0f};            // VHAL 车速（km/h），D 挡模式兜底用
// ---- 实时截图：请求位图 + RGB 结果（/snap.jpg） ----
static std::atomic<int> g_snapReq{0};          // bit0..3 = front/rear/left/right
static std::atomic<bool> g_panoDumpReq{false};   // 调试：抓一张全景原帧到 /data/local/tmp/pano.raw
static std::atomic<int> g_snapDone{0};
static std::mutex g_snapMu;
static std::condition_variable g_snapCv;
static std::vector<uint8_t> g_snapRgb[4];      // 1280*800*3
static std::atomic<bool> g_cleanupBusy{false};    // 已有清理任务在跑/排队
static std::atomic<bool> g_cleanupPending{false}; // 请求一次目录清理
static std::atomic<bool> g_screenOff{false};          // App 通过 screen_state 文件上报
static std::atomic<bool> g_camWanted{true};           // 熄屏时释放相机，让厂商 360/倒车影像独占

// 「空闲」判定：没在录制（暂停/下电/相机被释放）。
// 用途只有一个 —— **停车/下电时把周期线程的唤醒频率降下来**。
// 车友反馈（2026-11 起）：记录仪「阻止休眠」。根因不是拿了唤醒锁（我们从不拿），
// 而是空闲时仍每秒唤醒 12 次左右：encodeLoop 的 100ms 等待、powerOffLoop 的 1s 循环 +
// 2s VHAL 查询、heartbeat 2s 写盘、cpuSample 2s、screen 2s、App 侧 2s 轮询。
// 在挂起式(s2idle)车机上，这等于每隔一秒被叫醒一次，永远进不了深睡。
// 空闲时把整体降到 ~1 次/10 秒；录制中保持原频率（反正 25fps 本来就在唤醒）。
static bool recIdle() {
    if (g_powerMode.load() == 0) return true;    // 下电
    if (g_effPaused.load()) return true;         // 暂停/手动停录/导出
    if (!g_camWanted.load()) return true;        // 相机已释放
    return false;
}

static int64_t monoNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

static void setThreadName(const char* n) {
    pthread_setname_np(pthread_self(), n);   // 15 字节上限；top / cputop 里就能看出是谁
}



static void writeDefaultSettings() {
    if (access(g_confPath.c_str(), F_OK) == 0) return;
    FILE* f = fopen(g_confPath.c_str(), "w");
    if (!f) return;
    fprintf(f, "bitrate=%d\nseg=%d\nmax_mb=%lld\npaused=0\nwatermark=1\npark_hours=0\n", g_bitrate, g_segSec,
            g_maxBytes / (1024 * 1024));
    fclose(f);
    chmod(g_confPath.c_str(), 0666);
}

static uint32_t crc32of(const uint8_t* d, size_t n);   // 定义在 PNG 那段

enum ConfigResult { CFG_MISSING = 0, CFG_OK = 1, CFG_INCOMPLETE = 2 };

// 读一份 key=value 配置。
// App 写完会在末尾追加 "#sum=<crc32(前面所有字节)>"：读到半截（截断写/掉电）时校验失败，
// 整份忽略并把结果告诉调用方（下一轮重试），避免"paused=1 丢了、用户明明暂停却在录"。
static ConfigResult applyConfigFile(const char* path, int* bitrate, int* seg, long long* maxMb,
                                    bool* paused, bool* watermark, bool* event, float* impactG,
                                    std::string* storage) {
    FILE* f = fopen(path, "rb");
    if (f == nullptr) return CFG_MISSING;
    std::string data;
    {
        char buf[512];
        size_t n;
        while ((n = fread(buf, 1, sizeof(buf), f)) > 0) data.append(buf, n);
        fclose(f);
    }
    size_t sumPos = data.rfind("#sum=");
    if (sumPos != std::string::npos) {
        bool checkOk = (sumPos == 0 || data[sumPos - 1] == '\n');
        uint32_t want = 0;
        if (checkOk) want = (uint32_t)strtoul(data.c_str() + sumPos + 5, nullptr, 16);
        if (!checkOk || crc32of((const uint8_t*)data.data(), sumPos) != want) {
            static int64_t lastWarn = 0;
            if (monoNs() - lastWarn > 10000000000LL) {
                lastWarn = monoNs();
                ALOGW("dashcamd: %s checksum mismatch (half-written?), ignored this round", path);
            }
            return CFG_INCOMPLETE;
        }
    }
    size_t pos = 0;
    while (pos < data.size()) {
        size_t eol = data.find('\n', pos);
        std::string line = data.substr(pos, eol == std::string::npos ? std::string::npos : eol - pos);
        pos = (eol == std::string::npos) ? data.size() : eol + 1;
        if (line.empty() || line[0] == '#') continue;
        char key[64] = {0}, val[64] = {0};
        if (sscanf(line.c_str(), "%63[^=]=%63s", key, val) != 2) continue;
        if (strcmp(key, "bitrate") == 0) *bitrate = atoi(val);
        else if (strcmp(key, "seg") == 0) *seg = atoi(val);
        else if (strcmp(key, "max_mb") == 0) *maxMb = atoll(val);
        else if (strcmp(key, "park_hours") == 0) {
            double h = atof(val);
            if (h < 0) h = 0;
            if (h > 24) h = 24;
            g_parkHours.store(h);
        }
        else if (strcmp(key, "paused") == 0) *paused = atoi(val) != 0;
        else if (strcmp(key, "watermark") == 0) *watermark = atoi(val) != 0;
        else if (strcmp(key, "blind_size") == 0) {
            int v = atoi(val);
            if (v >= 0 && v <= 3) g_blindSize.store(v);
        }
        else if (strcmp(key, "blind_view") == 0) {
            int v = atoi(val);
            if (v >= 0 && v <= 2) g_blindView.store(v);
        }
        else if (strcmp(key, "blind_yaw_l") == 0) {
            int v = atoi(val);
            if (v >= -60 && v <= 60) g_blindYawL.store(v);
        }
        else if (strcmp(key, "blind_yaw_r") == 0) {
            int v = atoi(val);
            if (v >= -60 && v <= 60) g_blindYawR.store(v);
        }
        else if (strcmp(key, "blind_yaw") == 0) {   // 老键：两侧同值，兼容旧配置
            int v = atoi(val);
            if (v >= -60 && v <= 60) { g_blindYawL.store(v); g_blindYawR.store(v); }
        }
        else if (strcmp(key, "blind_roll_l") == 0) {
            int v = atoi(val);
            if (v >= -40 && v <= 40) g_blindRollL.store(v);
        }
        else if (strcmp(key, "blind_roll_r") == 0) {
            int v = atoi(val);
            if (v >= -40 && v <= 40) g_blindRollR.store(v);
        }
        else if (strcmp(key, "blind_roll") == 0) {   // 老键：两侧同值
            int v = atoi(val);
            if (v >= -40 && v <= 40) { g_blindRollL.store(v); g_blindRollR.store(v); }
        }
        else if (strcmp(key, "blind_view_l") == 0) {
            int v = atoi(val);
            if (v >= 0 && v <= 3) g_blindViewL.store(v);
        }
        else if (strcmp(key, "blind_view_r") == 0) {
            int v = atoi(val);
            if (v >= 0 && v <= 3) g_blindViewR.store(v);
        }
        else if (strcmp(key, "blind_fov") == 0) {
            int v = atoi(val);
            if (v >= 40 && v <= 170) g_blindFov.store(v);
        }
        else if (strcmp(key, "blind_pitch") == 0) {
            int v = atoi(val);
            if (v >= -60 && v <= 60) { g_blindPitch.store(v); g_blindPitchL.store(-1000); g_blindPitchR.store(-1000); }
        }
        else if (strcmp(key, "blind_pitch_l") == 0) {
            int v = atoi(val);
            if (v >= -60 && v <= 60) g_blindPitchL.store(v);
        }
        else if (strcmp(key, "blind_pitch_r") == 0) {
            int v = atoi(val);
            if (v >= -60 && v <= 60) g_blindPitchR.store(v);
        }
        else if (strcmp(key, "rec_mode") == 0) {
            int v = atoi(val);
            if (v == 2) v = 0;              // 3.7.7 起删除「D 挡触发」，老配置回落自动录制
            if (v >= 0 && v <= 1) g_recMode.store(v);
        }
        else if (strcmp(key, "event") == 0) *event = atoi(val) != 0;
        else if (strcmp(key, "impact_g") == 0) *impactG = (float)atof(val);
        else if (strcmp(key, "storage") == 0) *storage = val;
        else if (strcmp(key, "speed_ms") == 0) g_speedIsMsPerSec.store(atoi(val) != 0);
        else if (strcmp(key, "wm_vi_speed") == 0) g_wmSpeed.store(atoi(val) != 0);
        else if (strcmp(key, "wm_vi_gear") == 0) g_wmGear.store(atoi(val) != 0);
        else if (strcmp(key, "wm_vi_batt") == 0) g_wmBatt.store(atoi(val) != 0);
        else if (strcmp(key, "wm_vi_fuel") == 0) g_wmFuel.store(atoi(val) != 0);
        else if (strcmp(key, "wm_vi_temp") == 0) g_wmTemp.store(atoi(val) != 0);
        else if (strcmp(key, "wm_vi_tire") == 0) g_wmTire.store(atoi(val) != 0);
        else if (strcmp(key, "emerg_pct") == 0) {
            int v = atoi(val);
            if (v >= 10 && v <= 80) g_emergPct.store(v);
        }
        else if (strcmp(key, "blind_ms") == 0) {
            int v = atoi(val);
            if (v >= 500 && v <= 15000) g_blindHoldMs.store(v);
        }
        else if (strcmp(key, "auto_tether") == 0) g_autoTether.store(atoi(val) != 0);
    }
    return CFG_OK;
}

static std::string resolveDir(const std::string& pref, bool* fellBack);
static void ensureDir();
static std::string emergDirFor(const std::string& dir);
static std::string emergDirFor(const std::string& dir);
static std::string findUsbMount();
static bool dirWritable(const std::string& dir, std::string* why = nullptr);
static std::string statusText();
static void serveLog(int fd);
static void serveBotCfgGet(int fd);
static void serveBotCfgPost(int fd, const std::string& body);
static std::string lanIp();
static std::string statusMountSummary();
static std::string handleCtl(const std::string& cmd);
static std::string carPropsBatch();   // 诊断：车辆属性原始输出
static bool vhalSetInt32(int32_t propId, int32_t areaId, int32_t val);


// U 盘后插 / 拔插后重新可用：定期重试切回去（不依赖配置文件变化）
static bool retryUsbStorage() {
    static int64_t lastRetry = 0;
    if (g_storagePref != "usb" || g_dir != g_internalDir) return false;
    int64_t now = monoNs();
    if (now - lastRetry < 5LL * 1000000000LL) return false;
    lastRetry = now;
    bool fb = false;
    std::string d = resolveDir("usb", &fb);
    if (fb || d.empty() || d == g_dir) return false;
    g_dir = d;
    g_emergDir = emergDirFor(d);
    ensureDir();
    g_usbFail.clear();
    ALOGI("dashcamd: usb became available -> switched to %s", d.c_str());
    return true;
}


static void loadSettings() {
    if (g_recOnPath.empty()) {
        g_recOnPath = "/data/media/0/Android/data/com.dashcam.viewer/files/rec_on";
    }
    int64_t now = monoNs();
    if (now - g_lastConfCheck < 1000000000LL) return;
    g_lastConfCheck = now;

    // settings.conf = daemon 写的默认值；settings_app.conf = App 写的（优先级更高）
    static int64_t mtime[4] = {-1, -1, -1, -1};
    // 配置：daemon 默认 + App 写入（App 私有目录优先，重装后 UID 变化也能用）
    std::string appDir = "/data/media/0/Android/data/com.dashcam.viewer/files";
    std::string paths[4] = {
        g_internalDir + "/settings.conf",
        g_internalDir + "/settings_app.conf",
        appDir + "/settings_app.conf",
        appDir + "/settings_app.conf",
    };

    bool changed = false;
    for (int i = 0; i < 4; i++) {
        struct stat st;
        if (stat(paths[i].c_str(), &st) == 0) {
            if (st.st_mtime != mtime[i]) {
                mtime[i] = st.st_mtime;
                changed = true;
            }
        }
    }
    if (!changed) return;

    int bitrate = g_bitrate, seg = g_segSec;
    long long maxMb = g_maxBytes / (1024 * 1024);
    bool paused = g_paused.load();
    bool wm = g_watermark.load();
    bool ev = g_eventEnabled.load();
    float impact = g_impactThreshold.load();
    std::string storage = g_storagePref;
    ConfigResult r0 = applyConfigFile(paths[0].c_str(), &bitrate, &seg, &maxMb, &paused, &wm,
                                      &ev, &impact, &storage);
    ConfigResult r1 = applyConfigFile(paths[1].c_str(), &bitrate, &seg, &maxMb, &paused, &wm,
                                      &ev, &impact, &storage);
    ConfigResult r2 = applyConfigFile(paths[2].c_str(), &bitrate, &seg, &maxMb, &paused, &wm,
                                      &ev, &impact, &storage);
    // 有文件读到半截：清掉 mtime 记录，1 秒后再试（否则这次跳过就再也不会重读）
    if (r0 == CFG_INCOMPLETE) mtime[0] = -1;
    if (r1 == CFG_INCOMPLETE) mtime[1] = -1;
    if (r2 == CFG_INCOMPLETE) mtime[2] = -1;

    bool storageChanged = (storage != g_storagePref);
    if (storageChanged) {
        g_storagePref = storage;
        bool fellBack = false;
        std::string newDir = resolveDir(g_storagePref, &fellBack);
        if (fellBack) ALOGW("dashcamd: USB storage not available, using internal");
        if (newDir != g_dir) {
            g_dir = newDir;
            g_emergDir = emergDirFor(g_dir);
            ALOGI("dashcamd: storage switched to %s", g_dir.c_str());
        }
    }
    bool needRestart = (bitrate != g_bitrate) || (seg != g_segSec) || storageChanged;

    if (retryUsbStorage()) needRestart = true;
    g_bitrate = bitrate;
    g_segSec = seg;
    g_maxBytes = maxMb * 1024 * 1024;
    {
        int ov = g_pauseOverride.load();
        if (ov >= 0) paused = (ov == 1);
    }
    g_paused.store(paused);
    g_watermark.store(wm);
    g_eventEnabled.store(ev);
    // 老配置是"含重力总加速度"（1.2/1.5/1.8），新口径是动态增量，>1.0 的按默认 0.3 处理
    if (impact > 0.05f && impact <= 1.0f) g_impactThreshold.store(impact);
    else if (impact > 1.0f) g_impactThreshold.store(0.30f);
    // 只在"生效值真的变了"时打日志：配置读到半截会每秒重试，否则日志会刷屏
    {
        static std::string lastSig;
        char sig[192];
        snprintf(sig, sizeof(sig), "%d/%d/%lld/%d/%d/%d/%.2f/%s/%d", g_bitrate, g_segSec, maxMb,
                 paused ? 1 : 0, wm ? 1 : 0, ev ? 1 : 0, g_impactThreshold.load(),
                 g_storagePref.c_str(), g_recMode.load());
        if (lastSig != sig) {
            lastSig = sig;
            ALOGI("dashcamd: settings loaded bitrate=%d seg=%d max=%lldMB paused=%d watermark=%d "
                  "event=%d impact=%.2fg rec_mode=%d",
                  g_bitrate, g_segSec, maxMb, paused ? 1 : 0, wm ? 1 : 0, ev ? 1 : 0,
                  g_impactThreshold.load(), g_recMode.load());
        }
    }
    if (needRestart) openSegment();
}

static bool sendAllOk(int fd, const void* buf, size_t len) {
    const char* p = (const char*)buf;
    while (len > 0) {
        ssize_t n = write(fd, p, len);
        if (n <= 0) return false;
        p += n;
        len -= (size_t)n;
    }
    return true;
}

static void sendAll(int fd, const void* buf, size_t len) {
    const char* p = (const char*)buf;
    int stalls = 0;
    while (len > 0) {
        ssize_t n = write(fd, p, len);
        if (n > 0) {
            p += n;
            len -= (size_t)n;
            stalls = 0;
            continue;
        }
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (++stalls > 3) return;      // 对端一直不收：放弃，交给调用方 close
            continue;
        }
        return;                            // EPIPE 等：直接放弃
    }
}

// URL 里传进来的文件名/前缀白名单。没有它，/get?name=../../xxx 就能以 root 读任意文件。
static bool safeName(const std::string& s) {
    if (s.empty() || s.size() > 128) return false;
    if (s.find("..") != std::string::npos) return false;
    for (char c : s) {
        bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  c == '_' || c == '-' || c == '.';
        if (!ok) return false;   // 顺带挡掉 '/' 与 '\0'
    }
    return true;
}

static void send400(int fd) {
    const char* r = "HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
    sendAll(fd, r, strlen(r));
}

static std::string jsonEscape(const std::string& in) {
    std::string out;
    for (char c : in) {
        if (c == '"' || c == '\\') out += '\\';
        out += c;
    }
    return out;
}

static bool isVideoName(const std::string& n) {
    if (n.size() > 5 && n.compare(n.size() - 5, 5, ".h264") == 0) return true;
    if (n.size() > 4 && n.compare(n.size() - 4, 4, ".mp4") == 0) return true;
    return false;
}

static bool isMp4Name(const std::string& n) {
    return n.size() > 4 && n.compare(n.size() - 4, 4, ".mp4") == 0;
}

// 列出某目录下的分段：prefix + 每路大小
static std::string listJson(const std::string& dir, const std::string& kind) {
    std::map<std::string, std::map<std::string, std::pair<std::string, long long>>> segs;
    struct dirent* e;
    if (DIR* d = opendir(dir.c_str())) {
        while ((e = readdir(d)) != nullptr) {
            std::string name = e->d_name;
            if (name.size() < 20 || !isVideoName(name)) continue;
            std::string prefix = name.substr(0, 15);
            std::string ch;
            for (const char* c : {"rear", "right", "left", "front"}) {
                std::string tag = std::string("_") + c + "_";
                if (name.find(tag) != std::string::npos) {
                    ch = c;
                    break;
                }
            }
            struct stat st;
            if (ch.empty() || stat((dir + "/" + name).c_str(), &st) != 0) continue;
            segs[prefix][ch] = {name, (long long)st.st_size};
        }
        closedir(d);
    }
    std::string out = "{\"kind\":\"" + kind + "\",\"segments\":[";
    bool first = true;
    for (auto it = segs.rbegin(); it != segs.rend(); ++it) {
        if (!first) out += ",";
        first = false;
        long long total = 0;
        for (auto& kv : it->second) total += kv.second.second;
        bool isEvent = access((dir + "/" + it->first + ".event").c_str(), F_OK) == 0;
        int durSec = g_segSec > 0 ? g_segSec : 60;
        if (!g_curPrefix.empty() && it->first == g_curPrefix) {
            auto el = std::chrono::duration_cast<std::chrono::seconds>(
                          std::chrono::steady_clock::now() - g_segStart).count();
            if (el > 0 && el < durSec) durSec = (int)el;
        }
        out += "{\"prefix\":\"" + jsonEscape(it->first) + "\",\"kind\":\"" + kind +
               "\",\"event\":" + (isEvent ? "true" : "false") +
               ",\"dur\":" + std::to_string(durSec) +
               ",\"bytes\":" + std::to_string(total) + ",\"files\":{";
        bool f2 = true;
        for (auto& kv : it->second) {
            if (!f2) out += ",";
            f2 = false;
            out += "\"" + kv.first + "\":{\"name\":\"" + jsonEscape(kv.second.first) +
                   "\",\"size\":" + std::to_string(kv.second.second) + "}";
        }
        out += "}}";
    }
    out += "]}";
    return out;
}

static void serveFile(int fd, const std::string& path, const std::string& range,
                      const char* forceType = nullptr, const char* disposition = nullptr) {
    struct stat st;
    if (stat(path.c_str(), &st) != 0) {
        const char* r = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        sendAll(fd, r, strlen(r));
        return;
    }
    long long start = 0, end = st.st_size - 1;
    bool partial = false;
    if (range.rfind("bytes=", 0) == 0) {
        long long a = 0, b = -1;
        if (sscanf(range.c_str() + 6, "%lld-%lld", &a, &b) >= 1) {
            start = a;
            if (b >= 0) end = b;
            partial = true;
        }
    }
    if (start > end || start >= st.st_size) {
        const char* r = "HTTP/1.1 416 Range Not Satisfiable\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        sendAll(fd, r, strlen(r));
        return;
    }
    const char* ctype = forceType;
    if (ctype == nullptr) {
        if (path.size() > 4 && path.compare(path.size() - 4, 4, ".mp4") == 0) ctype = "video/mp4";
        else if (path.size() > 4 && path.compare(path.size() - 4, 4, ".png") == 0) ctype = "image/png";
        else ctype = "application/octet-stream";
    }
    long long len = end - start + 1;
    std::string head = std::string("HTTP/1.1 ") + (partial ? "206 Partial Content" : "200 OK")
            + "\r\nContent-Type: " + ctype
            + "\r\nContent-Length: " + std::to_string(len)
            + "\r\nAccept-Ranges: bytes\r\nCache-Control: no-store\r\n";
    if (partial) {   // 浏览器的媒体栈要求 206 必须带 Content-Range
        head += "Content-Range: bytes " + std::to_string(start) + "-"
                + std::to_string(end) + "/" + std::to_string((long long)st.st_size) + "\r\n";
    }
    if (disposition != nullptr) head += std::string("Content-Disposition: ") + disposition + "\r\n";
    head += "Connection: close\r\n\r\n";
    sendAll(fd, head.data(), head.size());
    int f = open(path.c_str(), O_RDONLY);
    if (f < 0) return;
    lseek(f, start, SEEK_SET);
    char buf[65536];
    long long left = len;
    while (left > 0) {
        size_t want = (size_t)std::min<long long>(sizeof(buf), left);
        ssize_t n = read(f, buf, want);
        if (n <= 0) break;
        sendAll(fd, buf, (size_t)n);
        left -= n;
    }
    close(f);
}



// ---------------- 旧 fMP4 修复：补 sidx / 回填时长 / 补 mehd ----------------
// 早期版本写出的分段：moov 里没有 mehd、mvhd/mdhd/tkhd 时长为 0、也没有 sidx。
// 对 ExoPlayer 来说这就是"不可 seek、总长未知"的流（拖进度条回开头、总时长读到文件尾才准）。
// 首次播放时把文件重排成：
//   ftyp + moov(回填时长 + 补 mehd) + sidx(覆盖全部片段) + [moof + mdat]...
// 结果按「路径|大小|mtime」缓存，和转封装缓存同一思路。

struct Mp4Span {
    std::string type;
    size_t off = 0, size = 0, hdr = 8;
};

static inline uint32_t mp4Rd32(const uint8_t* p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
static inline uint64_t mp4Rd64(const uint8_t* p) {
    return ((uint64_t)mp4Rd32(p) << 32) | mp4Rd32(p + 4);
}
static inline void mp4Wr32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);  p[3] = (uint8_t)v;
}

static bool mp4Walk(const uint8_t* d, size_t off, size_t end, std::vector<Mp4Span>& out) {
    out.clear();
    while (off + 8 <= end) {
        uint64_t sz = mp4Rd32(d + off);
        size_t hdr = 8;
        if (sz == 1) {
            if (off + 16 > end) return false;
            sz = mp4Rd64(d + off + 8);
            hdr = 16;
        } else if (sz == 0) {
            sz = end - off;
        }
        if (sz < hdr || (uint64_t)off + sz > end) return false;
        Mp4Span b;
        b.type.assign((const char*)d + off + 4, 4);
        b.off = off; b.size = (size_t)sz; b.hdr = hdr;
        out.push_back(std::move(b));
        off += (size_t)sz;
    }
    return true;
}

// 一个 moof 的起始时间（tfdt）和总时长（trun durations 之和）
static bool mp4FragTiming(const uint8_t* d, size_t n, int64_t& start, uint32_t& dur) {
    start = -1;
    dur = 0;
    bool any = false;
    std::vector<Mp4Span> kids;
    if (!mp4Walk(d, 0, n, kids)) return false;
    // 传进来的是整个 moof：先把 moof 这一层剥掉，再找 traf
    if (kids.size() == 1 && kids[0].type == "moof") {
        if (!mp4Walk(d, kids[0].off + kids[0].hdr, kids[0].off + kids[0].size, kids)) return false;
    }
    for (const Mp4Span& k : kids) {
        if (k.type != "traf") continue;
        std::vector<Mp4Span> tk;
        if (!mp4Walk(d, k.off + k.hdr, k.off + k.size, tk)) return false;
        for (const Mp4Span& t : tk) {
            if (t.type == "tfdt") {
                int ver = d[t.off + t.hdr];
                start = (ver == 1) ? (int64_t)mp4Rd64(d + t.off + t.hdr + 4)
                                   : (int64_t)mp4Rd32(d + t.off + t.hdr + 4);
            } else if (t.type == "trun") {
                uint32_t flags = mp4Rd32(d + t.off + t.hdr) & 0xFFFFFFu;
                uint32_t cnt = mp4Rd32(d + t.off + t.hdr + 4);
                size_t p = t.off + t.hdr + 8;
                const size_t lim = t.off + t.size;
                if (flags & 0x1) p += 4;          // data_offset
                if (flags & 0x4) p += 4;          // first_sample_flags
                for (uint32_t i = 0; i < cnt; i++) {
                    if (flags & 0x100) {
                        if (p + 4 > lim) return false;
                        dur += mp4Rd32(d + p);
                        p += 4;
                    } else {
                        dur += 40;                 // 没写时长时按 25fps 兜底
                    }
                    if (flags & 0x200) p += 4;
                    if (flags & 0x400) p += 4;
                    if (flags & 0x800) p += 4;
                    if (p > lim) return false;
                }
                any = true;
            }
        }
    }
    return any;
}

// 能不能直接交给播放器：要求 moov 后面紧跟一条覆盖整段的 sidx。
// 我们边录边写只能做到"每片一条 sidx"（reference_count=1），这种流 ExoPlayer 要读到
// 文件尾才知道总时长，所以除"正在录"的文件外都要重排一次（结果缓存）。
static bool mp4SeekReady(const std::string& path, const struct stat& st) {
    if (time(nullptr) - (long)st.st_mtime < 5) return true;   // 还在录：别动，让它继续长
    int f = open(path.c_str(), O_RDONLY);
    if (f < 0) return true;
    uint8_t buf[65536];
    size_t got = 0;
    while (got < sizeof(buf)) {
        ssize_t r = read(f, buf + got, sizeof(buf) - got);
        if (r <= 0) break;
        got += (size_t)r;
    }
    close(f);
    if (got < 64) return true;
    size_t off = 0;
    bool seenMoov = false;
    while (off + 8 <= got) {
        uint64_t sz = mp4Rd32(buf + off);
        size_t hdr = 8;
        if (sz == 1) {
            if (off + 16 > got) return false;
            sz = mp4Rd64(buf + off + 8);
            hdr = 16;
        } else if (sz == 0) {
            return false;
        }
        if (sz < hdr || off + sz > got) return false;
        std::string type((const char*)buf + off + 4, 4);
        if (type == "moov") {
            seenMoov = true;
        } else if (seenMoov) {
            // moov 之后第一个盒子：必须是版 0 的 sidx，而且引用数够多（覆盖整段）
            if (type != "sidx") return false;
            if (off + hdr + 24 > got) return false;
            const uint8_t* p = buf + off + hdr;
            if (p[0] != 0) return false;                             // version 1 有 64 位字段，不认
            // size(4)+type(4)=hdr；version/flags(4)+refID(4)+ts(4)+ept(4)+first_offset(4)+reserved(2)+count(2)
            uint16_t cnt = (uint16_t)((p[22] << 8) | p[23]);
            return cnt >= 8;
        }
        off += (size_t)sz;
    }
    return false;
}

static bool mp4RepairFile(const std::string& path, std::vector<uint8_t>& out) {
    int f = open(path.c_str(), O_RDONLY);
    if (f < 0) return false;
    struct stat st = {};
    if (fstat(f, &st) != 0 || st.st_size < 1024) { close(f); return false; }
    const long long fsz = st.st_size;

    auto readAt = [&](long long off, size_t n, std::vector<uint8_t>& dst) -> bool {
        dst.resize(n);
        size_t got = 0;
        while (got < n) {
            ssize_t r = pread(f, dst.data() + got, n - got, off + (long long)got);
            if (r <= 0) return false;
            got += (size_t)r;
        }
        return true;
    };

    struct Frag {
        long long moofOff = 0, mdatOff = 0, mdatSize = 0;
        size_t moofSize = 0;
        int64_t start = 0;
        uint32_t dur = 0;
    };
    std::vector<uint8_t> ftypBytes, moovBytes;
    std::vector<Frag> frags;
    long long off = 0;
    long long pendMoof = -1;
    size_t pendMoofSize = 0;
    while (off + 8 <= fsz) {
        uint8_t hdr[16];
        ssize_t got = pread(f, hdr, 8, off);
        if (got < 8) break;
        uint64_t sz = mp4Rd32(hdr);
        size_t hdrLen = 8;
        if (sz == 1) {
            if (pread(f, hdr, 16, off) < 16) break;
            sz = mp4Rd64(hdr + 8);
            hdrLen = 16;
        } else if (sz == 0) {
            sz = (uint64_t)(fsz - off);
        }
        if (sz < hdrLen || off + (long long)sz > fsz) break;
        std::string type((const char*)hdr + 4, 4);
        if (type == "ftyp") {
            if (!readAt(off, (size_t)sz, ftypBytes)) break;
        } else if (type == "moov") {
            if (!readAt(off, (size_t)sz, moovBytes)) break;
        } else if (type == "moof") {
            pendMoof = off;
            pendMoofSize = (size_t)sz;
        } else if (type == "mdat" && pendMoof >= 0) {
            Frag fr;
            fr.moofOff = pendMoof; fr.moofSize = pendMoofSize;
            fr.mdatOff = off; fr.mdatSize = (long long)sz;
            frags.push_back(fr);
            pendMoof = -1;
        }
        off += (long long)sz;
    }
    if (ftypBytes.empty() || moovBytes.empty() || frags.empty() || frags.size() > 20000) {
        close(f);
        return false;
    }

    // 逐片算时间轴（老文件没有 sidx，全靠 tfdt/trun 推）
    int64_t endMs = 0;
    for (Frag& fr : frags) {
        std::vector<uint8_t> moof;
        if (!readAt(fr.moofOff, fr.moofSize, moof)) { close(f); return false; }
        int64_t start = -1;
        uint32_t dur = 0;
        if (!mp4FragTiming(moof.data(), moof.size(), start, dur)) { close(f); return false; }
        fr.start = (start >= 0) ? start : endMs;
        fr.dur = dur;
        endMs = std::max(endMs, fr.start + (int64_t)dur);
    }
    const uint32_t totalMs = (uint32_t)std::max<int64_t>(0, endMs);

    // 回填 moov 里的三个时长（origin writer 都是 version 0）
    auto findType = [&](const char* t) -> long {
        for (size_t i = 0; i + 4 <= moovBytes.size(); i++) {
            if (memcmp(moovBytes.data() + i, t, 4) == 0) return (long)i;
        }
        return -1;
    };
    long mv = findType("mvhd"), md = findType("mdhd"), tk = findType("tkhd");
    if (mv < 0 || md < 0 || tk < 0) { close(f); return false; }
    if (moovBytes[(size_t)mv + 4] != 0 || moovBytes[(size_t)md + 4] != 0
            || moovBytes[(size_t)tk + 4] != 0) {
        close(f);
        return false;      // 64 位版本的盒子不在本修复范围内，原样发
    }
    uint32_t mvTs = mp4Rd32(moovBytes.data() + mv + 16);
    uint32_t mdTs = mp4Rd32(moovBytes.data() + md + 16);
    if (mvTs == 0) mvTs = 1000;
    if (mdTs == 0) mdTs = 1000;
    uint32_t movieMs = (mvTs == mdTs) ? totalMs
            : (uint32_t)((int64_t)totalMs * mvTs / mdTs);
    mp4Wr32(moovBytes.data() + mv + 20, movieMs);
    mp4Wr32(moovBytes.data() + md + 20, totalMs);
    mp4Wr32(moovBytes.data() + tk + 24, movieMs);

    // 补 mehd（没有的话）
    long me = findType("mehd");
    if (me < 0) {
        long mx = findType("mvex");
        if (mx < 0) { close(f); return false; }
        uint32_t mvexSize = mp4Rd32(moovBytes.data() + mx - 4);
        size_t insertAt = (size_t)(mx - 4) + mvexSize;
        if (insertAt > moovBytes.size()) { close(f); return false; }
        uint8_t mehd[16] = {0,0,0,16,'m','e','h','d',0,0,0,0,0,0,0,0};
        mp4Wr32(mehd + 12, totalMs);
        moovBytes.insert(moovBytes.begin() + (long)insertAt, mehd, mehd + 16);
        mp4Wr32(moovBytes.data() + mx - 4, mvexSize + 16);
        mp4Wr32(moovBytes.data(), mp4Rd32(moovBytes.data()) + 16);
    } else {
        mp4Wr32(moovBytes.data() + me + 8, totalMs);
    }

    // 一条覆盖全部片段的 sidx（DASH 风格）：ExoPlayer 一读 moov 就知道总长、能精确 seek
    fmp4::FBox sidx;
    {
        size_t a = sidx.beginFull("sidx", 0, 0);
        sidx.u32(1);                 // reference_ID
        sidx.u32(mdTs);              // timescale
        sidx.u32(0);                 // earliest_presentation_time
        sidx.u32(0);                 // first_offset（紧跟着就是第一个 moof）
        sidx.u16(0);                 // reserved
        sidx.u16((int)frags.size()); // reference_count
        for (const Frag& fr : frags) {
            uint64_t ref = (uint64_t)fr.moofSize + (uint64_t)fr.mdatSize;
            sidx.u32((uint32_t)(ref & 0x7FFFFFFFu));
            sidx.u32(fr.dur);
            sidx.u32(0x90000000u);   // starts_with_SAP=1, SAP_type=1
        }
        sidx.end(a);
    }

    out.clear();
    out.reserve(ftypBytes.size() + moovBytes.size() + sidx.d.size() + (size_t)fsz);
    out.insert(out.end(), ftypBytes.begin(), ftypBytes.end());
    out.insert(out.end(), moovBytes.begin(), moovBytes.end());
    out.insert(out.end(), sidx.d.begin(), sidx.d.end());
    std::vector<uint8_t> moofBuf;
    for (const Frag& fr : frags) {
        if (!readAt(fr.moofOff, fr.moofSize, moofBuf)) { close(f); out.clear(); return false; }
        out.insert(out.end(), moofBuf.begin(), moofBuf.end());
        size_t base = out.size();
        out.resize(base + (size_t)fr.mdatSize);
        long long left = fr.mdatSize;
        size_t written = 0;
        while (left > 0) {
            size_t want = (size_t)std::min<long long>(256 * 1024, left);
            ssize_t r = pread(f, out.data() + base + written, want, fr.mdatOff + (long long)written);
            if (r <= 0) { close(f); out.clear(); return false; }
            written += (size_t)r;
            left -= r;
        }
    }
    close(f);
    return true;
}

// ---------------- fMP4 -> 渐进式 MP4（给手机浏览器/相册用） ----------------
// iOS Safari 的 <video> 播不了分片 MP4（fMP4 只能走 HLS），下载到相册也解不了。
// 车里 App 用 ExoPlayer 无所谓，但「手机看」是浏览器，所以把分段重排成普通 MP4：
// ftyp + moov(mvhd/trak/stbl 完整采样表) + 单块 mdat。结果按「路径|大小|mtime」缓存；
// 只有带 web=1 的请求才走这一条。

static bool mp4ToProgressive(const std::string& path, std::vector<uint8_t>& out) {
    int f = open(path.c_str(), O_RDONLY);
    if (f < 0) return false;
    struct stat st = {};
    if (fstat(f, &st) != 0 || st.st_size < 1024) { close(f); return false; }
    const long long fsz = st.st_size;

    auto readAt = [&](long long off, size_t n, std::vector<uint8_t>& dst) -> bool {
        dst.resize(n);
        size_t got = 0;
        while (got < n) {
            ssize_t r = pread(f, dst.data() + got, n - got, off + (long long)got);
            if (r <= 0) return false;
            got += (size_t)r;
        }
        return true;
    };

    struct Smp { uint32_t dur = 0, size = 0; bool key = false; long long off = 0; };
    std::vector<Smp> smps;
    std::vector<uint8_t> moovBytes;
    long long off = 0;
    while (off + 8 <= fsz) {
        uint8_t hdr[16];
        if (pread(f, hdr, 8, off) < 8) break;
        uint64_t sz = mp4Rd32(hdr);
        size_t hdrLen = 8;
        if (sz == 1) {
            if (pread(f, hdr, 16, off) < 16) break;
            sz = mp4Rd64(hdr + 8);
            hdrLen = 16;
        } else if (sz == 0) {
            sz = (uint64_t)(fsz - off);
        }
        if (sz < hdrLen || off + (long long)sz > fsz) break;
        std::string type((const char*)hdr + 4, 4);
        if (type == "moov") {
            if (!readAt(off, (size_t)sz, moovBytes)) break;
        } else if (type == "moof") {
            std::vector<uint8_t> moof;
            if (!readAt(off, (size_t)sz, moof)) break;
            std::vector<Mp4Span> kids;
            if (!mp4Walk(moof.data(), 0, moof.size(), kids)) { close(f); return false; }
            if (kids.size() == 1 && kids[0].type == "moof") {
                if (!mp4Walk(moof.data(), kids[0].off + kids[0].hdr,
                             kids[0].off + kids[0].size, kids)) { close(f); return false; }
            }
            for (const Mp4Span& k : kids) {
                if (k.type != "traf") continue;
                std::vector<Mp4Span> tk;
                if (!mp4Walk(moof.data(), k.off + k.hdr, k.off + k.size, tk)) { close(f); return false; }
                for (const Mp4Span& t : tk) {
                    if (t.type != "trun") continue;
                    uint32_t flags = mp4Rd32(moof.data() + t.off + t.hdr) & 0xFFFFFFu;
                    uint32_t cnt = mp4Rd32(moof.data() + t.off + t.hdr + 4);
                    size_t p = t.off + t.hdr + 8;
                    const size_t lim = t.off + t.size;
                    long long doff = off;
                    if (flags & 0x1) {
                        doff = off + (long long)(int32_t)mp4Rd32(moof.data() + p);
                        p += 4;
                    }
                    if (flags & 0x4) p += 4;
                    for (uint32_t i = 0; i < cnt; i++) {
                        if (p + 12 > lim) { close(f); return false; }
                        Smp sm;
                        sm.dur = mp4Rd32(moof.data() + p);
                        sm.size = mp4Rd32(moof.data() + p + 4);
                        sm.key = (mp4Rd32(moof.data() + p + 8) & 0x02000000u) != 0;
                        sm.off = doff;
                        p += 12;
                        doff += (long long)sm.size;
                        smps.push_back(sm);
                    }
                }
            }
        }
        off += (long long)sz;
    }
    if (moovBytes.empty() || smps.empty() || smps.size() > 40000) { close(f); return false; }

    long mdTs = 1000, mvTs = 1000;
    {
        long i = -1;
        for (size_t k = 0; k + 20 <= moovBytes.size(); k++) {
            if (memcmp(moovBytes.data() + k, "mdhd", 4) == 0) { i = (long)k; break; }
        }
        if (i > 0 && moovBytes[(size_t)i + 4] == 0) mdTs = (long)mp4Rd32(moovBytes.data() + i + 16);
        i = -1;
        for (size_t k = 0; k + 20 <= moovBytes.size(); k++) {
            if (memcmp(moovBytes.data() + k, "mvhd", 4) == 0) { i = (long)k; break; }
        }
        if (i > 0 && moovBytes[(size_t)i + 4] == 0) mvTs = (long)mp4Rd32(moovBytes.data() + i + 16);
    }
    if (mdTs <= 0) mdTs = 1000;
    if (mvTs <= 0) mvTs = 1000;

    std::vector<uint8_t> avc1Box;
    {
        size_t i = moovBytes.size();
        for (size_t k = 0; k + 4 <= moovBytes.size(); k++) {
            if (memcmp(moovBytes.data() + k, "avc1", 4) == 0) { i = k; break; }
        }
        if (i == moovBytes.size() || i < 4) { close(f); return false; }
        long boxStart = (long)i - 4;
        uint32_t boxSize = mp4Rd32(moovBytes.data() + boxStart);
        if (boxSize < 8 || boxStart + (long)boxSize > (long)moovBytes.size()) { close(f); return false; }
        avc1Box.assign(moovBytes.begin() + boxStart, moovBytes.begin() + boxStart + boxSize);
    }

    uint64_t totalDur = 0;
    for (const Smp& sm : smps) totalDur += sm.dur;
    const uint32_t movieDur = (mvTs == mdTs) ? (uint32_t)totalDur
            : (uint32_t)(totalDur * (uint64_t)mvTs / (uint64_t)mdTs);

    fmp4::FBox ftyp;
    { size_t a = ftyp.begin("ftyp"); ftyp.str("isom"); ftyp.u32(512);
      ftyp.str("isom"); ftyp.str("iso2"); ftyp.str("avc1"); ftyp.str("mp41"); ftyp.end(a); }

    long stcoOffInMoov = -1;
    fmp4::FBox moov;
    {
        size_t a = moov.begin("moov");
        { size_t b = moov.beginFull("mvhd", 0); moov.u32(0); moov.u32(0);
          moov.u32((uint32_t)mvTs); moov.u32(movieDur);
          moov.u32(0x00010000); moov.u16(0x0100); moov.u16(0);
          for (int i = 0; i < 2; i++) moov.u32(0);      // reserved
          for (int i = 0; i < 9; i++) moov.u32(0);      // matrix
          for (int i = 0; i < 6; i++) moov.u32(0);      // pre_defined
          moov.u32(2); moov.end(b); }
        { size_t b = moov.begin("trak");
          { size_t c = moov.beginFull("tkhd", 0, 3); moov.u32(0); moov.u32(0); moov.u32(1);
            moov.u32(0); moov.u32(movieDur);
            moov.u32(0); moov.u32(0);                   // reserved[2]
            moov.u16(0); moov.u16(0); moov.u16(0); moov.u16(0);
            for (int i = 0; i < 9; i++) moov.u32(0);    // matrix
            moov.u32((uint32_t)1280 << 16); moov.u32((uint32_t)800 << 16); moov.end(c); }
          { size_t c = moov.begin("mdia");
            { size_t d = moov.beginFull("mdhd", 0); moov.u32(0); moov.u32(0);
              moov.u32((uint32_t)mdTs); moov.u32((uint32_t)totalDur);
              moov.u16(0x55c4); moov.u16(0); moov.end(d); }
            { size_t d = moov.beginFull("hdlr", 0); moov.u32(0); moov.str("vide");
              moov.u32(0); moov.u32(0); moov.u32(0); moov.str("VideoHandler"); moov.u8(0); moov.end(d); }
            { size_t d = moov.begin("minf");
              { size_t e = moov.beginFull("vmhd", 0, 1); moov.u16(0); moov.u16(0); moov.u16(0); moov.u16(0); moov.end(e); }
              { size_t e = moov.begin("dinf");
                { size_t g = moov.beginFull("dref", 0); moov.u32(1);
                  { size_t h = moov.beginFull("url ", 0, 1); moov.end(h); } moov.end(g); }
                moov.end(e); }
              { size_t e = moov.begin("stbl");
                { size_t g = moov.beginFull("stsd", 0); moov.u32(1);
                  moov.raw(avc1Box.data(), avc1Box.size()); moov.end(g); }
                { size_t g = moov.beginFull("stts", 0);
                  std::vector<std::pair<uint32_t, uint32_t>> runs;
                  for (const Smp& sm : smps) {
                      if (!runs.empty() && runs.back().first == sm.dur) runs.back().second++;
                      else runs.push_back({sm.dur, 1});
                  }
                  moov.u32((uint32_t)runs.size());
                  for (auto& r : runs) { moov.u32(r.second); moov.u32(r.first); }
                  moov.end(g); }
                { size_t g = moov.beginFull("stss", 0);
                  std::vector<uint32_t> keys;
                  for (size_t i = 0; i < smps.size(); i++) if (smps[i].key) keys.push_back((uint32_t)i + 1);
                  moov.u32((uint32_t)keys.size());
                  for (uint32_t k : keys) moov.u32(k);
                  moov.end(g); }
                { size_t g = moov.beginFull("stsc", 0); moov.u32(1); moov.u32(1); moov.u32(1); moov.u32(1); moov.end(g); }
                { size_t g = moov.beginFull("stsz", 0); moov.u32(0); moov.u32((uint32_t)smps.size());
                  for (const Smp& sm : smps) moov.u32(sm.size);
                  moov.end(g); }
                { size_t g = moov.beginFull("stco", 0); moov.u32((uint32_t)smps.size());
                  for (size_t i = 0; i < smps.size(); i++) moov.u32(0);   // 占位，最后回填
                  stcoOffInMoov = (long)moov.d.size() - 4 * (long)smps.size();
                  moov.end(g); }
                moov.end(e); }
              moov.end(d); }
            moov.end(c); }
          moov.end(b); }
        moov.end(a);
    }
    if (stcoOffInMoov < 0) { close(f); return false; }

    out.clear();
    out.reserve(ftyp.d.size() + moov.d.size() + (size_t)fsz);
    out.insert(out.end(), ftyp.d.begin(), ftyp.d.end());
    out.insert(out.end(), moov.d.begin(), moov.d.end());
    {
        uint64_t payload = 0;
        for (const Smp& sm : smps) payload += sm.size;
        uint8_t hdr[8];
        mp4Wr32(hdr, (uint32_t)(8 + payload));
        memcpy(hdr + 4, "mdat", 4);
        out.insert(out.end(), hdr, hdr + 8);
    }
    const size_t dataStart = out.size();
    std::vector<uint8_t> chunk;
    for (const Smp& sm : smps) {
        if (!readAt(sm.off, sm.size, chunk)) { close(f); out.clear(); return false; }
        out.insert(out.end(), chunk.begin(), chunk.end());
    }
    {
        uint64_t running = dataStart;
        for (size_t i = 0; i < smps.size(); i++) {
            mp4Wr32(out.data() + ftyp.d.size() + (size_t)stcoOffInMoov + 4 * i, (uint32_t)running);
            running += smps[i].size;
        }
    }
    close(f);
    return true;
}

// 内存里的 MP4 按 Range 发（和转封装那条路一致）
static void sendBufRange(int fd, const std::vector<uint8_t>& buf, const std::string& range,
                         const char* disposition) {
    const long long total = (long long)buf.size();
    long long start = 0, end = total - 1;
    bool partial = false;
    if (range.rfind("bytes=", 0) == 0) {
        long long a = 0, b = -1;
        if (sscanf(range.c_str() + 6, "%lld-%lld", &a, &b) >= 1) {
            start = a;
            if (b >= 0) end = b;
            partial = true;
        }
    }
    if (total <= 0 || start > end || start >= total) {
        const char* r = "HTTP/1.1 416 Range Not Satisfiable\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        sendAll(fd, r, strlen(r));
        return;
    }
    if (end >= total) end = total - 1;
    long long len = end - start + 1;
    std::string head = std::string("HTTP/1.1 ") + (partial ? "206 Partial Content" : "200 OK")
            + "\r\nContent-Type: video/mp4"
            + "\r\nContent-Length: " + std::to_string(len)
            + "\r\nAccept-Ranges: bytes\r\nCache-Control: no-store\r\n";
    if (partial) {
        head += "Content-Range: bytes " + std::to_string(start) + "-"
                + std::to_string(end) + "/" + std::to_string(total) + "\r\n";
    }
    if (disposition != nullptr) head += std::string("Content-Disposition: ") + disposition + "\r\n";
    head += "Connection: close\r\n\r\n";
    sendAll(fd, head.data(), head.size());
    sendAll(fd, buf.data() + start, (size_t)len);
}

// 修复结果缓存（一个分段播放时会发很多 Range 请求，不能每次都重排）。
// 按插入顺序淘汰最旧的，别像转封装那样"满了就全清"——四路一起打开时会互相把对方清掉。
// 网页用的渐进式 MP4 缓存（手机每次 Range 请求都要命中，不能每次重排）
static std::mutex g_webMu;
static std::map<std::string, std::shared_ptr<std::vector<uint8_t>>> g_webCache;
static std::deque<std::string> g_webOrder;
static size_t g_webBytes = 0;
static const size_t kWebMaxBytes = 160u * 1024 * 1024;

static std::mutex g_fixMu;
static std::map<std::string, std::shared_ptr<std::vector<uint8_t>>> g_fixCache;
static std::deque<std::string> g_fixOrder;
static size_t g_fixBytes = 0;
static const size_t kFixMaxBytes = 200u * 1024 * 1024;

static bool h264ToMp4(const std::string& path, std::vector<uint8_t>& out,
                      int width, int height, int fps);

// 导出路由（定义在 h264ToMp4 之后）
static bool expRoute(int fd, const std::string& path, const std::string& range);


// ---------------- 极简 PNG 输出（无压缩 deflate，够显示二维码） ----------------
static uint32_t crc32of(const uint8_t* d, size_t n) {
    static uint32_t tbl[256];
    static bool init = false;
    if (!init) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            tbl[i] = c;
        }
        init = true;
    }
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) c = tbl[(c ^ d[i]) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

static void putBE32(std::vector<uint8_t>& v, uint32_t x) {
    v.push_back(x >> 24); v.push_back(x >> 16); v.push_back(x >> 8); v.push_back(x);
}

static void pngChunk(std::vector<uint8_t>& out, const char* type,
                     const std::vector<uint8_t>& data) {
    putBE32(out, (uint32_t)data.size());
    std::vector<uint8_t> td(data);
    td.insert(td.begin(), type, type + 4);
    out.insert(out.end(), td.begin(), td.end());
    putBE32(out, crc32of(td.data(), td.size()));
}

// RGB888 -> PNG（deflate 用 stored block）
static std::vector<uint8_t> pngBytes(int w, int h, const std::vector<uint8_t>& rgb) {
    std::vector<uint8_t> raw;
    raw.reserve((size_t)(w * 3 + 1) * h);
    for (int y = 0; y < h; y++) {
        raw.push_back(0);   // filter none
        raw.insert(raw.end(), rgb.begin() + (size_t)y * w * 3,
                   rgb.begin() + (size_t)(y + 1) * w * 3);
    }
    std::vector<uint8_t> z;
    z.push_back(0x78); z.push_back(0x01);
    size_t pos = 0;
    while (pos < raw.size()) {
        size_t n = std::min<size_t>(65535, raw.size() - pos);
        bool last = (pos + n >= raw.size());
        z.push_back(last ? 1 : 0);
        z.push_back(n & 0xFF); z.push_back((n >> 8) & 0xFF);
        z.push_back((~n) & 0xFF); z.push_back(((~n) >> 8) & 0xFF);
        z.insert(z.end(), raw.begin() + pos, raw.begin() + pos + n);
        pos += n;
    }
    uint32_t a = 1, b = 0;
    for (uint8_t c : raw) { a = (a + c) % 65521; b = (b + a) % 65521; }
    putBE32(z, (b << 16) | a);

    std::vector<uint8_t> out;
    const uint8_t sig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    out.insert(out.end(), sig, sig + 8);
    std::vector<uint8_t> ihdr;
    putBE32(ihdr, (uint32_t)w); putBE32(ihdr, (uint32_t)h);
    ihdr.push_back(8); ihdr.push_back(2); ihdr.push_back(0); ihdr.push_back(0); ihdr.push_back(0);
    pngChunk(out, "IHDR", ihdr);
    pngChunk(out, "IDAT", z);
    pngChunk(out, "IEND", std::vector<uint8_t>());
    return out;
}

static bool writePng(const std::string& path, int w, int h, const std::vector<uint8_t>& rgb) {
    std::vector<uint8_t> out = pngBytes(w, h, rgb);
    if (out.empty()) return false;
    FILE* f = fopen(path.c_str(), "wb");
    if (f == nullptr) return false;
    fwrite(out.data(), 1, out.size(), f);
    fclose(f);
    chmod(path.c_str(), 0666);
    return true;
}

// 生成二维码 PNG（内容 = 手机访问网址），直接在内存里出字节，不落盘
// URL 解码（只用于 /qr.png?u= 这种自己拼的参数）
static std::string urlDecodeStr(const std::string& s) {
    auto hex = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '%' && i + 2 < s.size()) {
            int h = hex(s[i + 1]), l = hex(s[i + 2]);
            if (h >= 0 && l >= 0) { out.push_back((char)(h * 16 + l)); i += 2; continue; }
        }
        if (s[i] == '+') { out.push_back(' '); continue; }
        out.push_back(s[i]);
    }
    return out;
}

static std::vector<uint8_t> makeQrPngMem(const std::string& text) {
    uint8_t qr[qrcodegen_BUFFER_LEN_MAX];
    uint8_t tmp[qrcodegen_BUFFER_LEN_MAX];
    if (!qrcodegen_encodeText(text.c_str(), tmp, qr, qrcodegen_Ecc_LOW,
                              qrcodegen_VERSION_MIN, qrcodegen_VERSION_MAX,
                              qrcodegen_Mask_AUTO, true)) {
        return {};
    }
    int n = qrcodegen_getSize(qr);
    int scale = 10, quiet = 4;
    int w = (n + quiet * 2) * scale;
    std::vector<uint8_t> rgb((size_t)w * w * 3, 255);
    for (int y = 0; y < n; y++) {
        for (int x = 0; x < n; x++) {
            if (!qrcodegen_getModule(qr, x, y)) continue;
            for (int dy = 0; dy < scale; dy++) {
                for (int dx = 0; dx < scale; dx++) {
                    size_t px = (size_t)((y + quiet) * scale + dy) * w + (x + quiet) * scale + dx;
                    rgb[px * 3] = rgb[px * 3 + 1] = rgb[px * 3 + 2] = 0;
                }
            }
        }
    }
    return pngBytes(w, w, rgb);
}


// ---------------- 缩略图：4 路 NV12 -> 2x2 PNG（给手机页面用） ----------------
static void nv12ToRgb(const uint8_t* yuv, int w, int h, uint8_t* rgb) {
    const uint8_t* yp = yuv;
    const uint8_t* uv = yuv + (size_t)w * h;
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            int Y = yp[(size_t)y * w + x];
            int u = uv[(size_t)(y / 2) * w + (x & ~1)];
            int v = uv[(size_t)(y / 2) * w + (x & ~1) + 1];
            int c = Y - 16, d = u - 128, e = v - 128;
            int r = (298 * c + 409 * e + 128) >> 8;
            int g = (298 * c - 100 * d - 208 * e + 128) >> 8;
            int b = (298 * c + 516 * d + 128) >> 8;
            uint8_t* o = rgb + ((size_t)y * w + x) * 3;
            o[0] = (uint8_t)(r < 0 ? 0 : (r > 255 ? 255 : r));
            o[1] = (uint8_t)(g < 0 ? 0 : (g > 255 ? 255 : g));
            o[2] = (uint8_t)(b < 0 ? 0 : (b > 255 ? 255 : b));
        }
    }
}

// 单路缩略图 PNG（ch: 0=rear 1=right 2=left 3=front）
static bool thumbToPngOne(const std::string& thumbPath, const std::string& pngPath, int ch) {
    FILE* f = fopen(thumbPath.c_str(), "rb");
    if (f == nullptr) return false;
    const int w = 320, h = 200;
    const size_t one = (size_t)w * h * 3 / 2;
    std::vector<uint8_t> buf(one * 4);
    size_t got = fread(buf.data(), 1, buf.size(), f);
    fclose(f);
    if (got < buf.size() || ch < 0 || ch > 3) return false;
    std::vector<uint8_t> rgb((size_t)w * h * 3);
    nv12ToRgb(buf.data() + one * ch, w, h, rgb.data());
    return writePng(pngPath, w, h, rgb);
}

// 低清版：解码 320x200 后按目标宽度做最近邻缩小，PNG 体积小很多，App 先拿到当占位
static bool thumbToPngOneScaled(const std::string& thumbPath, const std::string& pngPath,
                                int ch, int outW) {
    FILE* f = fopen(thumbPath.c_str(), "rb");
    if (f == nullptr) return false;
    const int w = 320, h = 200;
    const size_t one = (size_t)w * h * 3 / 2;
    std::vector<uint8_t> buf(one * 4);
    size_t got = fread(buf.data(), 1, buf.size(), f);
    fclose(f);
    if (got < buf.size() || ch < 0 || ch > 3) return false;
    if (outW < 16) outW = 16;
    if (outW >= w) return thumbToPngOne(thumbPath, pngPath, ch);
    std::vector<uint8_t> full((size_t)w * h * 3);
    nv12ToRgb(buf.data() + one * ch, w, h, full.data());
    int outH = h * outW / w;
    if (outH < 1) outH = 1;
    std::vector<uint8_t> small((size_t)outW * outH * 3);
    for (int y = 0; y < outH; y++) {
        int sy = y * h / outH;
        for (int x = 0; x < outW; x++) {
            int sx = x * w / outW;
            const uint8_t* sp = full.data() + ((size_t)sy * w + sx) * 3;
            uint8_t* dp = small.data() + ((size_t)y * outW + x) * 3;
            dp[0] = sp[0]; dp[1] = sp[1]; dp[2] = sp[2];
        }
    }
    return writePng(pngPath, outW, outH, small);
}

// 把 <prefix>.thumb（4 路 NV12）拼成 2x2 网格 PNG
static bool thumbToPng(const std::string& thumbPath, const std::string& pngPath) {
    FILE* f = fopen(thumbPath.c_str(), "rb");
    if (f == nullptr) return false;
    const int w = 320, h = 200;
    const size_t one = (size_t)w * h * 3 / 2;
    std::vector<uint8_t> buf(one * 4);
    size_t got = fread(buf.data(), 1, buf.size(), f);
    fclose(f);
    if (got < buf.size()) return false;

    const int W = w * 2, H = h * 2;
    std::vector<uint8_t> rgb((size_t)W * H * 3, 20);
    std::vector<uint8_t> tmp((size_t)w * h * 3);
    for (int ch = 0; ch < 4; ch++) {
        nv12ToRgb(buf.data() + one * ch, w, h, tmp.data());
        int ox = (ch % 2) * w, oy = (ch / 2) * h;
        for (int y = 0; y < h; y++) {
            memcpy(&rgb[((size_t)(oy + y) * W + ox) * 3], &tmp[(size_t)y * w * 3], (size_t)w * 3);
        }
    }
    return writePng(pngPath, W, H, rgb);
}

// ==================== JPEG 输出（系统 libjpeg-turbo） ====================
// PNG 一张 3 MB，4G 上传要 10 秒；同样画面 q85 JPEG 只要 ~300 KB。
// 直接用系统 /system/lib64/libjpeg.so（Android 11 自带 libjpeg-turbo 2.0.2），
// 不增加包体积。jpeg_create_compress 会校验 JPEG_LIB_VERSION 和结构体大小，
// 万一头文件与库 ABI 不匹配，会走 error_exit -> longjmp，我们退回 PNG。

#include <csetjmp>
extern "C" {
#include <jpeglib.h>
}

struct JpegErrMgr {
    struct jpeg_error_mgr pub;
    jmp_buf jb;
};

static void jpegErrorExit(j_common_ptr cinfo) {
    JpegErrMgr* e = (JpegErrMgr*)cinfo->err;
    longjmp(e->jb, 1);
}

static bool writeJpeg(const std::string& path, int w, int h,
                      const uint8_t* rgb, int quality) {
    FILE* f = fopen(path.c_str(), "wb");
    if (f == nullptr) return false;

    struct jpeg_compress_struct cinfo;
    JpegErrMgr jerr;
    memset(&cinfo, 0, sizeof(cinfo));
    memset(&jerr, 0, sizeof(jerr));
    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = jpegErrorExit;

    if (setjmp(jerr.jb)) {
        jpeg_destroy_compress(&cinfo);
        fclose(f);
        remove(path.c_str());
        ALOGW("dashcamd: jpeg 编码失败（ABI 或参数问题），%s 已删除", path.c_str());
        return false;
    }

    jpeg_create_compress(&cinfo);
    jpeg_stdio_dest(&cinfo, f);
    cinfo.image_width = (JDIMENSION)w;
    cinfo.image_height = (JDIMENSION)h;
    cinfo.input_components = 3;
    cinfo.in_color_space = JCS_RGB;
    jpeg_set_defaults(&cinfo);
    jpeg_set_quality(&cinfo, quality, TRUE);
    cinfo.dct_method = JDCT_IFAST;      // 截图不需要最高精度，快一点
    jpeg_start_compress(&cinfo, TRUE);

    while (cinfo.next_scanline < cinfo.image_height) {
        JSAMPROW row = (JSAMPROW)(rgb + (size_t)cinfo.next_scanline * (size_t)w * 3);
        jpeg_write_scanlines(&cinfo, &row, 1);
    }

    jpeg_finish_compress(&cinfo);
    jpeg_destroy_compress(&cinfo);
    fclose(f);
    return true;
}

// 内存版 JPEG（不落盘，给实时截图用）
static bool jpegMem(const uint8_t* rgb, int w, int h, int quality,
                    std::vector<uint8_t>& out) {
    struct jpeg_compress_struct cinfo;
    JpegErrMgr jerr;
    memset(&cinfo, 0, sizeof(cinfo));
    memset(&jerr, 0, sizeof(jerr));
    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = jpegErrorExit;
    unsigned char* buf = nullptr;
    unsigned long size = 0;
    if (setjmp(jerr.jb)) {
        jpeg_destroy_compress(&cinfo);
        if (buf != nullptr) free(buf);
        return false;
    }
    jpeg_create_compress(&cinfo);
    jpeg_mem_dest(&cinfo, &buf, &size);
    cinfo.image_width = (JDIMENSION)w;
    cinfo.image_height = (JDIMENSION)h;
    cinfo.input_components = 3;
    cinfo.in_color_space = JCS_RGB;
    jpeg_set_defaults(&cinfo);
    jpeg_set_quality(&cinfo, quality, TRUE);
    cinfo.dct_method = JDCT_IFAST;
    jpeg_start_compress(&cinfo, TRUE);
    while (cinfo.next_scanline < cinfo.image_height) {
        JSAMPROW row = (JSAMPROW)(rgb + (size_t)cinfo.next_scanline * (size_t)w * 3);
        jpeg_write_scanlines(&cinfo, &row, 1);
    }
    jpeg_finish_compress(&cinfo);
    jpeg_destroy_compress(&cinfo);
    if (buf == nullptr) return false;
    out.assign(buf, buf + size);
    free(buf);
    return true;
}

// 连续的一路 YUYV -> RGB（BT.601），给实时截图用
static void yuyvContigToRgb(const uint8_t* pane, uint8_t* rgb) {
    const int stride = CAM_W * 2;
    for (int y = 0; y < CH_H; y++) {
        const uint8_t* row = pane + (size_t)y * stride;
        uint8_t* out = rgb + (size_t)y * CAM_W * 3;
        for (int x = 0; x < CAM_W; x += 2) {
            int Y0 = row[x * 2 + 0] - 16, U = row[x * 2 + 1] - 128;
            int Y1 = row[x * 2 + 2] - 16, V = row[x * 2 + 3] - 128;
            int r0 = (298 * Y0 + 409 * V + 128) >> 8;
            int g0 = (298 * Y0 - 100 * U - 208 * V + 128) >> 8;
            int b0 = (298 * Y0 + 516 * U + 128) >> 8;
            int r1 = (298 * Y1 + 409 * V + 128) >> 8;
            int g1 = (298 * Y1 - 100 * U - 208 * V + 128) >> 8;
            int b1 = (298 * Y1 + 516 * U + 128) >> 8;
            auto cl = [](int v) { return v < 0 ? 0 : (v > 255 ? 255 : v); };
            out[x * 3 + 0] = (uint8_t)cl(r0);
            out[x * 3 + 1] = (uint8_t)cl(g0);
            out[x * 3 + 2] = (uint8_t)cl(b0);
            out[x * 3 + 3] = (uint8_t)cl(r1);
            out[x * 3 + 4] = (uint8_t)cl(g1);
            out[x * 3 + 5] = (uint8_t)cl(b1);
        }
    }
}

// 编码线程每帧调一次：只做"拷 2MB"，YUV→RGB 和 JPEG 编码都丢给独立线程，
// 避免一次 /snap.jpg 把编码循环卡住（4 路 JPEG 在这颗 SoC 上要上百毫秒）。
static void captureSnapshots(const uint8_t* frame, int stride) {
    int req = g_snapReq.exchange(0);
    if (req == 0 || frame == nullptr) return;
    struct SnapJob {
        int mask = 0;
        std::vector<uint8_t> pane[4];
    };
    auto job = std::make_shared<SnapJob>();
    job->mask = req;
    for (int cam = 0; cam < NCH && cam < 4; cam++) {
        if (!(req & (1 << cam))) continue;
        job->pane[cam].resize((size_t)CAM_W * CH_H * 2);
        for (int y = 0; y < CH_H; y++) {
            memcpy(job->pane[cam].data() + (size_t)y * CAM_W * 2,
                   frame + (size_t)(cam + y * NCH) * (size_t)stride,
                   (size_t)CAM_W * 2);
        }
    }
    std::thread([job] {
        for (int cam = 0; cam < 4; cam++) {
            if (!(job->mask & (1 << cam))) continue;
            std::vector<uint8_t> rgb((size_t)CAM_W * CH_H * 3);
            yuyvContigToRgb(job->pane[cam].data(), rgb.data());
            {
                std::lock_guard<std::mutex> lk(g_snapMu);
                g_snapRgb[cam].swap(rgb);
                g_snapDone.fetch_or(1 << cam);
            }
            g_snapCv.notify_all();
        }
    }).detach();
}

// ==================== 从 H.264 抽帧（全分辨率截图，B 方案） ====================
// 缩略图只有 320x200，看不清细节。这里用 MediaCodec 解码指定分段，取第 N 帧，
// 按解码器给出的 stride/slice-height/color-format 还原成 RGB，再交给 writePng。
// 只在请求时解码，不占额外存储；结果按 (分段, 路, 秒) 缓存。

static std::mutex g_frameMu;          // 解码吃 CPU，串行化，避免并发把编码饿死

// 在目录里按 前缀_通道_ 找 .h264（文件名里带字节数，不能直接拼）
static bool findSegmentH264(const std::string& dir, const std::string& prefix,
                            const std::string& ch, std::string& out) {
    DIR* d = opendir(dir.c_str());
    if (d == nullptr) return false;
    const std::string tag = prefix + "_" + ch + "_";
    struct dirent* e;
    bool found = false;
    while ((e = readdir(d)) != nullptr) {
        std::string name = e->d_name;
        if (name.size() < tag.size() + 5) continue;
        if (name.compare(0, tag.size(), tag) != 0) continue;
        if (name.compare(name.size() - 5, 5, ".h264") != 0) continue;
        out = dir + "/" + name;
        found = true;
        break;
    }
    closedir(d);
    return found;
}

struct NalRef { size_t off; size_t len; int type; };

// H.264 Annex-B 拆 NAL（只记偏移/长度/类型；off 指向起始码，len 含起始码）
static void splitAnnexB(const uint8_t* d, size_t n, std::vector<NalRef>& out) {
    size_t i = 0;
    while (i + 4 < n) {
        bool sc3 = (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1);
        bool sc4 = (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 0 && d[i + 3] == 1);
        if (!sc3 && !sc4) { i++; continue; }
        size_t start = i;
        size_t p = i + (sc3 ? 3 : 4);
        while (p + 3 < n) {
            if (d[p] == 0 && d[p + 1] == 0 &&
                (d[p + 2] == 1 || (d[p + 2] == 0 && p + 3 < n && d[p + 3] == 1))) break;
            p++;
        }
        size_t end = (p + 3 < n) ? p : n;
        if (end > start + 4) {
            NalRef r;
            r.off = start;
            r.len = end - start;
            r.type = d[start + (sc3 ? 3 : 4)] & 0x1F;
            out.push_back(r);
        }
        i = (end > i) ? end : i + 4;
    }
}

static void splitAnnexB(const std::vector<uint8_t>& v, std::vector<NalRef>& out) {
    splitAnnexB(v.data(), v.size(), out);
}

// 起始码后面的 NAL 数据起点/长度（off/len 含起始码）
static size_t nalPayOff(const uint8_t* d, const NalRef& r) {
    return r.off + ((d[r.off + 2] == 1) ? 3 : 4);
}
static size_t nalPayLen(const uint8_t* d, const NalRef& r) {
    return r.len - (nalPayOff(d, r) - r.off);
}

// YUV420 平面缓冲 -> RGB（同时支持 I420 与 NV12）
static void yuvToRgb(const uint8_t* buf, size_t len, int stride, int sliceH,
                     int colorFmt, int cl, int ct, int cr, int cb,
                     std::vector<uint8_t>& rgb, int& outW, int& outH) {
    if (cr <= cl || cb <= ct) { cl = 0; ct = 0; cr = stride; cb = sliceH; }
    outW = cr - cl;
    outH = cb - ct;
    if (outW <= 0 || outH <= 0) return;
    rgb.resize((size_t)outW * outH * 3);

    const size_t ySize = (size_t)stride * sliceH;
    const uint8_t* yp = buf;
    const uint8_t* up = nullptr;
    const uint8_t* vp = nullptr;
    int uvStride = stride / 2;

    if (colorFmt == 19) {                      // COLOR_FormatYUV420Planar (I420)
        up = buf + ySize;
        vp = up + (size_t)uvStride * (sliceH / 2);
        if (len < ySize + 2 * (size_t)uvStride * (sliceH / 2)) return;
    } else {                                   // 21 semi-planar(NV12) / 其他按 NV12 处理
        up = buf + ySize;                      // U/V 交错
        vp = up;
        if (len < ySize + (size_t)uvStride * 2 * (sliceH / 2)) return;
    }

    for (int y = 0; y < outH; y++) {
        const int sy = ct + y;
        const uint8_t* yrow = yp + (size_t)sy * stride;
        uint8_t* dst = &rgb[(size_t)y * outW * 3];
        for (int x = 0; x < outW; x++) {
            const int sx = cl + x;
            int Y = yrow[sx];
            int U, V;
            if (colorFmt == 19) {
                U = up[(size_t)(sy / 2) * uvStride + sx / 2] - 128;
                V = vp[(size_t)(sy / 2) * uvStride + sx / 2] - 128;
            } else {
                const uint8_t* uv = up + (size_t)(sy / 2) * stride + (size_t)(sx / 2) * 2;
                U = uv[0] - 128;
                V = uv[1] - 128;
            }
            int c = Y - 16;
            if (c < 0) c = 0;
            int r = (298 * c + 409 * V + 128) >> 8;
            int g = (298 * c - 100 * U - 208 * V + 128) >> 8;
            int b = (298 * c + 516 * U + 128) >> 8;
            dst[x * 3 + 0] = (uint8_t)(r < 0 ? 0 : (r > 255 ? 255 : r));
            dst[x * 3 + 1] = (uint8_t)(g < 0 ? 0 : (g > 255 ? 255 : g));
            dst[x * 3 + 2] = (uint8_t)(b < 0 ? 0 : (b > 255 ? 255 : b));
        }
    }
}

static int fmtInt(AMediaFormat* f, const char* key, int def) {
    int32_t v = def;
    if (f == nullptr) return def;
    if (!AMediaFormat_getInt32(f, key, &v)) return def;
    return (int)v;
}

// 解码第 wantFrame 帧（0 起）
static bool decodeH264Frame(const std::string& file, int wantFrame,
                            std::vector<uint8_t>& rgb, int& outW, int& outH,
                            std::string& err) {
    FILE* f = fopen(file.c_str(), "rb");
    if (f == nullptr) { err = "打开文件失败"; return false; }
    std::vector<uint8_t> data;
    {
        fseek(f, 0, SEEK_END);
        long sz = ftell(f);
        fseek(f, 0, SEEK_SET);
        if (sz <= 0) { fclose(f); err = "空文件"; return false; }
        data.resize((size_t)sz);
        size_t got = fread(data.data(), 1, data.size(), f);
        fclose(f);
        data.resize(got);
    }
    if (data.size() < 1024) { err = "文件太小"; return false; }

    std::vector<NalRef> nals;
    splitAnnexB(data, nals);

    std::vector<uint8_t> sps, pps;
    size_t firstVcl = std::string::npos;
    for (size_t i = 0; i < nals.size(); i++) {
        if (nals[i].type == 7 && sps.empty())
            sps.assign(data.begin() + nals[i].off, data.begin() + nals[i].off + nals[i].len);
        else if (nals[i].type == 8 && pps.empty())
            pps.assign(data.begin() + nals[i].off, data.begin() + nals[i].off + nals[i].len);
        else if (nals[i].type == 5) { firstVcl = i; break; }
    }
    if (sps.empty() || pps.empty() || firstVcl == std::string::npos) {
        err = "找不到 SPS/PPS/关键帧";
        return false;
    }

    AMediaCodec* codec = AMediaCodec_createDecoderByType("video/avc");
    if (codec == nullptr) { err = "创建解码器失败"; return false; }

    AMediaFormat* fmt = AMediaFormat_new();
    AMediaFormat_setString(fmt, AMEDIAFORMAT_KEY_MIME, "video/avc");
    AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_WIDTH, CH_W);
    AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_HEIGHT, CH_H);
    AMediaFormat_setBuffer(fmt, "csd-0", sps.data(), sps.size());
    AMediaFormat_setBuffer(fmt, "csd-1", pps.data(), pps.size());
    media_status_t st = AMediaCodec_configure(codec, fmt, nullptr, nullptr, 0);
    AMediaFormat_delete(fmt);
    if (st != AMEDIA_OK) { AMediaCodec_delete(codec); err = "配置解码器失败"; return false; }
    if (AMediaCodec_start(codec) != AMEDIA_OK) {
        AMediaCodec_delete(codec); err = "启动解码器失败"; return false;
    }

    // 从 SPS 开始喂（带上关键帧前的参数集）
    size_t nextNal = (firstVcl >= 2) ? firstVcl - 2 : 0;
    bool inputDone = false;
    bool ok = false;
    int frameIdx = 0;
    int64_t ptsUs = 0;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(25);

    while (std::chrono::steady_clock::now() < deadline) {
        if (!inputDone) {
            ssize_t ii = AMediaCodec_dequeueInputBuffer(codec, 3000);
            if (ii >= 0) {
                size_t cap = 0;
                uint8_t* in = AMediaCodec_getInputBuffer(codec, (size_t)ii, &cap);
                if (in != nullptr && nextNal < nals.size() && cap > 0) {
                    NalRef& r = nals[nextNal];
                    size_t n = std::min(cap, r.len);
                    memcpy(in, data.data() + r.off, n);
                    AMediaCodec_queueInputBuffer(codec, (size_t)ii, 0, n, ptsUs, 0);
                    ptsUs += 40000;                 // 25fps
                    if (n == r.len) {
                        nextNal++;
                    } else {
                        r.off += n;
                        r.len -= n;
                    }
                } else {
                    AMediaCodec_queueInputBuffer(codec, (size_t)ii, 0, 0, 0,
                                                 AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM);
                    inputDone = true;
                }
            }
        }

        AMediaCodecBufferInfo info{};
        ssize_t oi = AMediaCodec_dequeueOutputBuffer(codec, &info, 3000);
        if (oi == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED ||
            oi == AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED || oi < 0) {
            continue;
        }
        if (info.size <= 0) {
            const bool eos = (info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) != 0;
            AMediaCodec_releaseOutputBuffer(codec, (size_t)oi, false);
            if (eos) break;
            continue;
        }

        const int cur = frameIdx++;
        if (cur == wantFrame) {
            size_t cap = 0;
            uint8_t* obuf = AMediaCodec_getOutputBuffer(codec, (size_t)oi, &cap);
            AMediaFormat* ofmt = AMediaCodec_getOutputFormat(codec);
            int stride = fmtInt(ofmt, AMEDIAFORMAT_KEY_STRIDE, CH_W);
            int sliceH = fmtInt(ofmt, AMEDIAFORMAT_KEY_SLICE_HEIGHT, CH_H);
            int cfmt = fmtInt(ofmt, AMEDIAFORMAT_KEY_COLOR_FORMAT, 21);
            int cl = fmtInt(ofmt, "crop-left", 0);
            int ct = fmtInt(ofmt, "crop-top", 0);
            int cr = fmtInt(ofmt, "crop-right", stride);
            int cb = fmtInt(ofmt, "crop-bottom", sliceH);
            if (ofmt) AMediaFormat_delete(ofmt);
            if (stride <= 0) stride = CH_W;
            if (sliceH <= 0) sliceH = CH_H;

            if (obuf != nullptr && cap > 0) {
                std::vector<uint8_t> out;
                int ow = 0, oh = 0;
                yuvToRgb(obuf, cap, stride, sliceH, cfmt, cl, ct, cr, cb, out, ow, oh);
                if (ow > 0 && oh > 0 && !out.empty()) {
                    rgb.swap(out);
                    outW = ow;
                    outH = oh;
                    ok = true;
                    ALOGI("dashcamd: frame decoded ch fmt=%d stride=%d slice=%d crop=%d,%d-%d,%d -> %dx%d",
                          cfmt, stride, sliceH, cl, ct, cr, cb, ow, oh);
                } else {
                    err = "YUV 转换失败";
                }
            } else {
                err = "取不到输出缓冲";
            }
            AMediaCodec_releaseOutputBuffer(codec, (size_t)oi, false);
            break;
        }
        AMediaCodec_releaseOutputBuffer(codec, (size_t)oi, false);
        if (info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) break;
    }

    AMediaCodec_stop(codec);
    AMediaCodec_delete(codec);
    if (!ok && err.empty())
        err = "解码结束（共 " + std::to_string(frameIdx) + " 帧，目标第 " + std::to_string(wantFrame) + " 帧）";
    return ok;
}

// 手机端页面：列分段 + 四路播放（HTML 内嵌，不依赖外部文件）
static std::string webPage(const std::string& token) {
    std::string html = R"PAGE(<!doctype html><html><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1,user-scalable=no">
<title>四路记录仪</title><style>
body{background:#0d0f13;color:#e8eef8;font-family:-apple-system,sans-serif;margin:0;padding:12px}
h1{font-size:17px;margin:4px 0 12px}
.item{background:#161b22;border-radius:10px;padding:10px;margin-bottom:10px}
.time{font-size:14px;color:#9fb0c8;margin-bottom:8px}
.ch{display:flex;gap:8px;flex-wrap:wrap}
.ch{display:flex;gap:8px;flex-wrap:wrap}

#player{position:sticky;top:0;z-index:20;background:#0d0f13;padding-bottom:6px}
video{width:100%;border-radius:10px;background:#000;margin:6px 0}
.tiles{display:flex;gap:6px;margin:8px 0}
.tile{position:relative;flex:1;border-radius:8px;overflow:hidden;background:#0a0c10}
.tile img{width:100%;display:block}
.tile .ph{aspect-ratio:16/10;display:flex;align-items:center;justify-content:center;
  background:#141a24;color:#5d7392;font-size:18px;font-weight:bold}
.tile .lb{position:absolute;left:4px;top:4px;background:rgba(0,0,0,.55);color:#cfe3ff;
font-size:11px;padding:1px 5px;border-radius:4px}
.tile .dlbtn{position:absolute;left:0;right:0;bottom:0;text-align:center;background:rgba(74,158,255,.92);
color:#fff;font-size:12px;padding:5px 0;text-decoration:none}
.tip{color:#7b8a9e;font-size:12px;margin-top:10px}
#filters{display:flex;gap:8px;margin:4px 0 10px;align-items:center;flex-wrap:wrap}
#filters button{background:#22303f;color:#cfe3ff;border:0;border-radius:8px;padding:8px 14px;font-size:13px}
#filters button.on{background:#2f6fd0;color:#fff}
#filters select{background:#22303f;color:#cfe3ff;border:0;border-radius:8px;padding:9px 10px;font-size:13px}
.head{display:flex;align-items:center;gap:8px}
.head input{width:20px;height:20px;margin:0}
.head .time{flex:1;margin:0}
#bar{position:fixed;left:0;right:0;bottom:0;background:#1a2230;border-top:1px solid #2a3646;
padding:10px 12px;display:none;gap:10px;align-items:center;z-index:30}
#bar span{flex:1;color:#4A9EFF;font-size:14px;font-weight:bold}
#bar button{background:#22303f;color:#e8eef8;border:0;border-radius:8px;padding:9px 14px;font-size:14px}
#bar button.del{color:#FF6B6B}
.liveCh{background:#22303f;color:#cfe3ff;border:0;border-radius:8px;padding:8px 16px;font-size:14px}
.liveCh.on{background:#2f6fd0;color:#fff}
body{padding-bottom:70px}
</style></head><body>
<h1>四路记录仪</h1>
<div class="item" id="liveCard">
  <div class="time" style="margin-bottom:6px">实时画面 <span id="liveTip" style="color:#7b8a9e"></span></div>
  <img id="liveImg" style="width:100%;border-radius:8px;background:#000;display:block" alt="实时">
  <div class="ch" style="margin-top:8px">
    <button class="liveCh on" data-ch="front">前</button>
    <button class="liveCh" data-ch="left">左</button>
    <button class="liveCh" data-ch="right">右</button>
    <button class="liveCh" data-ch="rear">后</button>
  </div>
</div>
<h1 style="font-size:15px;color:#9fb0c8">最近录像</h1>
<div id="player"></div>
<div id="filters">
<button id="fAll" class="on">全部</button>
<button id="fEvent">仅紧急</button>
<select id="fDate"><option value="">全部日期</option></select>
<button id="fReload">刷新</button>
</div>
<div id="list">加载中…</div>
<script>document.getElementById('list').textContent='加载中… '+location.host;</script>
<div class="tip">点「前/左/右/后」播放对应画面；勾选左侧方框可批量删除。</div>
<div id="bar"><span id="barText">已选 0 段</span>
<button id="btnAll">全选</button>
<button id="btnDel" class="del">删除</button>
<button id="btnCancel">取消</button></div>
<script>
var K='__TOKEN__';
var IS_WX=/MicroMessenger/i.test(navigator.userAgent);
var IS_IOS=/iPhone|iPad|iPod/i.test(navigator.userAgent);
var IS_ANDROID=/Android/i.test(navigator.userAgent);

// ---- 实时画面 ----
var liveCh='front';
function setLive(ch){
  liveCh=ch||liveCh;
  var img=document.getElementById('liveImg');
  var tip=document.getElementById('liveTip');
  tip.textContent='连接中…';
  img.onerror=function(){ tip.textContent='（暂无画面：可能在暂停/切段）'; };
  img.onload=function(){ tip.textContent=''; };
  // 加时间戳避免浏览器复用旧连接
  img.src='/live.mjpg?ch='+liveCh+'&fps=5&q=60&w=640&k='+K+'&t='+Date.now();
  var btns=document.querySelectorAll('.liveCh');
  for(var i=0;i<btns.length;i++){
    btns[i].className='liveCh'+(btns[i].getAttribute('data-ch')===liveCh?' on':'');
  }
}
(function(){
  var btns=document.querySelectorAll('.liveCh');
  for(var i=0;i<btns.length;i++){
    btns[i].addEventListener('click',function(){ setLive(this.getAttribute('data-ch')); });
  }
  setLive('front');
})();

function play(kind,name){
  var src='/mp4?kind='+kind+'&name='+name+'&k='+K+'&web=1';
  playDirect(src,document.getElementById('player'));
}
function playDirect(src,p){
  p.innerHTML='';
  if(IS_WX){
    var hint=document.createElement('div');
    hint.style.cssText='color:#8fa8c4;font-size:12px;padding:4px 6px';
    hint.textContent='微信里若播放失败，点右上角「···」→「在浏览器打开」';
    p.appendChild(hint);
  }
  var tip=document.createElement('div');
  tip.style.cssText='color:#9fb0c8;font-size:12px;padding:6px';
  tip.textContent='正在加载视频…';
  p.appendChild(tip);
  var v=document.createElement('video');
  v.controls=true;v.playsInline=true;v.preload='auto';
  v.setAttribute('playsinline','');v.setAttribute('webkit-playsinline','');
  v.src=src;
  v.addEventListener('error',function(){ tryBlob(src,p); },false);
  p.appendChild(v);
  v.play&&v.play().catch(function(){});
}
function tryBlob(src,p){
  var x=new XMLHttpRequest();
  x.open('GET',src,true);
  x.responseType='blob';
  x.onload=function(){
    if(x.status!==200&&x.status!==206){
      try{
        var fr=new FileReader();
        fr.onload=function(){serverMsg(p,src,fr.result);};
        fr.readAsText(x.response);
      }catch(e){fail(p,src);}
      return;
    }
    var url=URL.createObjectURL(x.response);
    var v=document.createElement('video');
    v.controls=true;v.playsInline=true;v.autoplay=true;
    v.setAttribute('playsinline','');v.setAttribute('webkit-playsinline','');
    v.src=url;
    v.addEventListener('error',function(){ fail(p,src); },false);
    p.innerHTML='';p.appendChild(v);
    v.play&&v.play().catch(function(){});
  };
  x.onerror=function(){ fail(p,src); };
  x.send();
}
function serverMsg(p,src,msg){
  var txt=(msg||'').trim().slice(0,120);
  var head=/还没录完|关键帧/.test(txt)?'这段还在录制中':'播放失败';
  p.innerHTML='<div style="color:#FFB020;font-size:15px;padding:14px;line-height:1.9">'
    +'<div style="font-weight:bold;margin-bottom:6px">'+head+'</div>'
    +'<div style="color:#cfe3ff;font-size:13px">'+(txt||'请稍后再试')+'</div>'
    +'<div style="margin-top:10px;color:#8fa8c4;font-size:13px">'
    +'换上一段（已录制完成的）可以直接播放。</div>'
    +'<div style="margin-top:8px"><a style="color:#4A9EFF" href="'+src+'">下载这段</a></div></div>';
}
function fail(p,src){
  var how=IS_IOS?'请点右上角「···」→「在 Safari 中打开」'
        :(IS_ANDROID?'请点右上角「···」→「在浏览器打开」（用 Chrome 等系统浏览器）'
                    :'请换一个浏览器打开');
  p.innerHTML='<div style="color:#FF6B6B;font-size:13px;padding:10px;line-height:1.9">'
    +'这个浏览器播不了（内置浏览器会拦局域网 HTTP 视频）<br>'
    +how+'<br>'
    +'<a style="color:#4A9EFF" href="'+src+'">或点这里下载这段录像</a></div>';
}
var selected={};
var CH=[['front','前'],['left','左'],['rear','后'],['right','右']];
function keyOf(kind,prefix){return kind+'|'+prefix;}
function updateBar(){
  var n=Object.keys(selected).length;
  document.getElementById('bar').style.display=n>0?'flex':'none';
  document.getElementById('barText').textContent='已选 '+n+' 段';
}
function showDl(tile,href){
  if(tile.querySelector('.dlbtn'))return;
  var a=document.createElement('a');
  a.className='dlbtn';a.textContent='下载';a.href=href;a.setAttribute('download','');
  tile.appendChild(a);
}
function bindTile(tile,onTap,dlHref){
  var timer=null,longPressed=false;
  function start(){longPressed=false;timer=setTimeout(function(){longPressed=true;showDl(tile,dlHref);},550);}
  function cancel(){if(timer){clearTimeout(timer);timer=null;}}
  tile.addEventListener('touchstart',start,{passive:true});
  tile.addEventListener('touchmove',cancel,{passive:true});
  tile.addEventListener('touchend',function(){cancel();if(!longPressed)onTap();});
  tile.addEventListener('mousedown',start);
  tile.addEventListener('mouseup',function(){cancel();if(!longPressed)onTap();});
  tile.addEventListener('mouseleave',cancel);
  tile.addEventListener('contextmenu',function(e){e.preventDefault();showDl(tile,dlHref);});
}
var ALL=[];
var fMode='all', fDate='';
function applyFilter(){
  var list=ALL.filter(function(s){
    if(fMode==='event' && !(s.kind==='emergency'||s.event))return false;
    if(fDate && (s.prefix||'').substr(0,8)!==fDate)return false;
    return true;
  });
  renderList(list);
}
function render(data){
  // 普通 + 紧急按时间倒序混排（以前把紧急数组直接拼在前面，导致"全部"里紧急总排在前面）
  var all=(data.normal&&data.normal.segments||[]).concat(data.emergency&&data.emergency.segments||[]);
  all.sort(function(a,b){return (b.prefix||'').localeCompare(a.prefix||'');});
  ALL=all;
  // 填充日期下拉
  var dates={};
  all.forEach(function(s){var d=(s.prefix||'').substr(0,8);if(d)dates[d]=1;});
  var sel=document.getElementById('fDate');
  var keys=Object.keys(dates).sort().reverse();
  sel.innerHTML='<option value="">全部日期</option>';
  keys.forEach(function(d){
    var o=document.createElement('option');o.value=d;
    o.textContent=d.substr(0,4)+'-'+d.substr(4,2)+'-'+d.substr(6,2);
    sel.appendChild(o);
  });
  sel.value=fDate;
  applyFilter();
}
function renderList(segs){
  var el=document.getElementById('list');
  el.innerHTML='';
  selected={};updateBar();
  if(!segs.length){el.innerHTML='<div class="item">没有符合条件的录像</div>';return;}
  segs.slice(0,200).forEach(function(s){
    var f=s.files||{};
    var box=document.createElement('div');box.className='item';
    box.setAttribute('data-key',keyOf(s.kind,s.prefix));
    var head=document.createElement('div');head.className='head';
    var cb=document.createElement('input');cb.type='checkbox';
    cb.addEventListener('change',function(){
      var k=keyOf(s.kind,s.prefix);
      if(cb.checked)selected[k]={kind:s.kind,prefix:s.prefix};else delete selected[k];
      updateBar();
    });
    var t=document.createElement('div');t.className='time';
    t.textContent=(s.prefix||'')+'　'+Math.round((s.bytes||0)/1048576)+' MB';
    if(s.kind==='emergency'||s.event){
      var tag=document.createElement('span');
      tag.textContent='紧急';
      tag.style.cssText='margin-left:8px;padding:1px 6px;border-radius:4px;'
        +'background:#e5484d;color:#fff;font-size:12px;';
      t.appendChild(tag);
    }
    head.appendChild(cb);head.appendChild(t);box.appendChild(head);

    var tiles=document.createElement('div');tiles.className='tiles';
    CH.forEach(function(pair){
      var name=pair[0],label=pair[1];
      var file=f[name];
      var tile=document.createElement('div');tile.className='tile';
      var im=document.createElement('img');
      im.loading='lazy';
      im.onerror=function(){
        im.style.display='none';
        var ph=document.createElement('div');
        ph.className='ph';
        ph.textContent=label;
        tile.insertBefore(ph,tile.firstChild);
      };
      im.src='/thumb1.png?kind='+s.kind+'&prefix='+s.prefix+'&ch='+name+'&k='+K;
      var lb=document.createElement('div');lb.className='lb';lb.textContent=label;
      tile.appendChild(im);tile.appendChild(lb);
      if(file){
        bindTile(tile,
          function(){play(s.kind,file.name);},
          '/dl?kind='+s.kind+'&name='+file.name+'&k='+K+'&web=1');
      }
      tiles.appendChild(tile);
    });
    box.appendChild(tiles);
    el.appendChild(box);
  });
}
function deleteSelected(){
  var keys=Object.keys(selected);
  if(!keys.length)return;
  if(!confirm('确定删除选中的 '+keys.length+' 段录像？删除后无法恢复。'))return;
  var left=keys.length;
  keys.forEach(function(k){
    var it=selected[k];
    var x=new XMLHttpRequest();
    x.open('GET','/delete?kind='+it.kind+'&prefix='+it.prefix+'&k='+K,true);
    x.onload=x.onerror=function(){
      if(x.status===200){
        var el=document.querySelector('[data-key="'+k+'"]');
        if(el)el.parentNode.removeChild(el);
      }
      if(--left===0){selected={};updateBar();}
    };
    x.send();
  });
}
document.getElementById('btnCancel').addEventListener('click',function(){
  var cbs=document.querySelectorAll('.head input');
  for(var i=0;i<cbs.length;i++)cbs[i].checked=false;
  selected={};updateBar();
});
document.getElementById('btnAll').addEventListener('click',function(){
  var cbs=document.querySelectorAll('.head input');
  for(var i=0;i<cbs.length;i++){
    if(cbs[i].checked)continue;
    cbs[i].checked=true;
    cbs[i].dispatchEvent(new Event('change'));
  }
});
document.getElementById('btnDel').addEventListener('click',deleteSelected);
function on(id,ev,fn){var e=document.getElementById(id);if(e)e.addEventListener(ev,fn);}
on('fAll','click',function(){
  fMode='all';this.classList.add('on');
  document.getElementById('fEvent').classList.remove('on');applyFilter();
});
on('fEvent','click',function(){
  fMode='event';this.classList.add('on');
  document.getElementById('fAll').classList.remove('on');applyFilter();
});
on('fDate','change',function(){
  fDate=this.value;applyFilter();
});
on('fReload','click',function(){
  document.getElementById('list').innerHTML='加载中…';
  load();
});
function load(){
  var done=false;
  var timer=setTimeout(function(){
    if(done)return;
    done=true;
    document.getElementById('list').innerHTML=
      '<div class="item">连不上车机（8 秒超时）<br>'+
      '请确认手机和车机连的是<i>同一个热点</i>，然后点「刷新」</div>';
  },8000);
  fetch('/list?k='+K).then(function(r){return r.json()}).then(function(d){
    if(done)return;done=true;clearTimeout(timer);render(d);
  }).catch(function(e){
    if(done)return;done=true;clearTimeout(timer);
    document.getElementById('list').innerHTML=
      '<div class="item">读取失败：'+e+'<br>请确认手机与车机在同一热点，或重新扫码</div>';
  });
}
load();
</script></body></html>)PAGE";
    size_t pos = html.find("__TOKEN__");
    if (pos != std::string::npos) html.replace(pos, 9, token);
    return html;
}

static void handleHttpClient(int fd);

static std::atomic<int> g_httpConns{0};   // 正在处理的 HTTP 连接数（防线程堆积）

static void httpServerLoop() {
    setThreadName("http");
    int srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) return;
    int one = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    int port = 0;
    for (int p = HTTP_PORT; p < HTTP_PORT + 10; p++) {
        struct sockaddr_in addr = {};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_ANY);   // 局域网也能访问（带令牌）
        addr.sin_port = htons(p);
        if (bind(srv, (struct sockaddr*)&addr, sizeof(addr)) == 0) {
            port = p;
            break;
        }
        ALOGW("dashcamd: port %d busy (%s), trying next", p, strerror(errno));
    }
    if (port == 0) {
        ALOGE("dashcamd: no free http port");
        close(srv);
        return;
    }
    {
        // 令牌持久化：重启后二维码/收藏的地址仍然有效
        // 注意：部分车机 SELinux 不允许 HAL 域写 /data/local/tmp，这里多试几处
        std::string tokPathStr;
        {
            std::vector<std::string> cands = {
                    g_dir + "/.token",
                    "/data/vendor/dashcam/token",
                    "/data/local/tmp/dashcam.token",
            };
            for (const auto& c : cands) {
                std::string d = c.substr(0, c.find_last_of('/'));
                mkdir(d.c_str(), 0777);
                FILE* probe = fopen(c.c_str(), "a");
                if (probe != nullptr) {
                    fclose(probe);
                    tokPathStr = c;
                    break;
                }
            }
            if (tokPathStr.empty()) tokPathStr = "/data/local/tmp/dashcam.token";
        }
        const char* tokPath = tokPathStr.c_str();
        char tb[32] = {0};
        FILE* tf = fopen(tokPath, "r");
        if (tf != nullptr) {
            if (fgets(tb, sizeof(tb), tf) != nullptr) {
                for (char* c = tb; *c; c++) if (*c == '\n' || *c == '\r') *c = 0;
            }
            fclose(tf);
        }
        if (strlen(tb) < 6) {
            snprintf(tb, sizeof(tb), "%08x",
                     (unsigned)(time(nullptr) ^ (getpid() << 16) ^ (uintptr_t)&port));
            FILE* wf = fopen(tokPath, "w");
            if (wf != nullptr) {
                fputs(tb, wf);
                fclose(wf);
                chmod(tokPath, 0666);
            }
        }
        g_token = tb;
    }
    g_httpPort.store(port);
    fcntl(srv, F_SETFD, FD_CLOEXEC);
    listen(srv, 64);
    ALOGI("dashcamd: http server on 127.0.0.1:%d", port);
    while (g_httpRun.load()) {
        int fd = accept(srv, nullptr, nullptr);
        if (fd < 0) {
            usleep(200 * 1000);
            continue;
        }
        // 关键：必须给发送设超时。客户端提前断开（App 超时、手机浏览器退出）时，
        // 阻塞 write 会永远卡在 sk_stream_wait_memory，detach 出去的线程就泄漏了
        // （2026-11-21 实测：一个半小时积了 156 个这样的线程）。
        {
            struct timeval sndto = {5, 0};
            setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &sndto, sizeof(sndto));
        }
        // 并发上限：线程堆积（客户端断开但 write 卡住/连接不关）会让 pthread_create 失败，
        // 以前 std::thread 构造抛 std::system_error 没人接 → std::terminate → 整个 daemon
        // abort（2026-12-07 13:42、14:29 各崩一次，tombstone 就指向这里）。
        if (g_httpConns.load() >= 32) {
            static const char kBusy[] = "HTTP/1.1 503 Busy\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            (void)!write(fd, kBusy, sizeof(kBusy) - 1);
            close(fd);
            ALOGW("dashcamd: http too many conns (%d), rejected", g_httpConns.load());
            continue;
        }
        g_httpConns.fetch_add(1);
        try {
            std::thread([fd]() {
                try {
                    handleHttpClient(fd);
                } catch (...) {
                    ALOGE("dashcamd: http handler threw, conn dropped");
                    close(fd);
                }
                g_httpConns.fetch_sub(1);
            }).detach();
        } catch (const std::exception& e) {
            g_httpConns.fetch_sub(1);
            close(fd);
            ALOGE("dashcamd: http thread create failed: %s (conns=%d)", e.what(),
                  g_httpConns.load());
        } catch (...) {
            g_httpConns.fetch_sub(1);
            close(fd);
            ALOGE("dashcamd: http thread create failed (unknown)");
        }
    }
    close(srv);
}


static void handleHttpClient(int fd) {
    struct timeval tv = {3, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    char req[4096] = {0};
    ssize_t n = read(fd, req, sizeof(req) - 1);
    if (n <= 0) {
        struct sockaddr_in p2 = {};
        socklen_t pl2 = sizeof(p2);
        char pip2[32] = "?";
        if (getpeername(fd, (struct sockaddr*)&p2, &pl2) == 0) {
            inet_ntop(AF_INET, &p2.sin_addr, pip2, sizeof(pip2));
        }
        ALOGW("dashcamd: http conn from %s closed before request (n=%zd)", pip2, n);
        close(fd);
        return;
    }
    std::string request(req, (size_t)n);
    std::string range;
    size_t rp = request.find("Range: ");
    if (rp == std::string::npos) rp = request.find("range: ");
    if (rp != std::string::npos) {
        size_t e = request.find("\r\n", rp);
        range = request.substr(rp + 7, e - rp - 7);
    }
    std::string line = request.substr(0, request.find("\r\n"));
    std::string method = line.substr(0, line.find(' '));
    std::string path = line.substr(line.find(' ') + 1);
    path = path.substr(0, path.find(' '));

    // POST 表单（飞书配置二维码）：把 body 读完（上限 4KB）
    std::string postBody;
    if (method == "POST") {
        size_t clPos = request.find("Content-Length: ");
        if (clPos == std::string::npos) clPos = request.find("content-length: ");
        size_t want = 0;
        if (clPos != std::string::npos) want = (size_t)atoi(request.c_str() + clPos + 16);
        if (want > 4096) want = 4096;
        size_t hdrEnd = request.find("\r\n\r\n");
        if (hdrEnd != std::string::npos) {
            postBody = request.substr(hdrEnd + 4);
            while (postBody.size() < want) {
                char more[1024];
                ssize_t m = read(fd, more, sizeof(more));
                if (m <= 0) break;
                postBody.append(more, (size_t)m);
            }
            if (postBody.size() > want) postBody.resize(want);
        }
    }

    // 是否来自本机（App 自己）；外部访问必须带令牌
    struct sockaddr_in peer = {};
    socklen_t plen = sizeof(peer);
    bool localPeer = false;
    if (getpeername(fd, (struct sockaddr*)&peer, &plen) == 0) {
        localPeer = (ntohl(peer.sin_addr.s_addr) == 0x7f000001);
    }
    std::string token;
    size_t tk = path.find("k=");
    if (tk != std::string::npos) {
        token = path.substr(tk + 2);
        size_t amp = token.find('&');
        if (amp != std::string::npos) token = token.substr(0, amp);
    }
    const bool isCtl = (path.rfind("/ctl?", 0) == 0);
    if ((isCtl || !localPeer) && (g_token.empty() || token != g_token)) {
        char pip[32] = {0};
        inet_ntop(AF_INET, &peer.sin_addr, pip, sizeof(pip));
        ALOGW("dashcamd: http 403 %s from %s (bad token '%s')", path.c_str(), pip, token.c_str());
        const char* body = "403 need token";
        char head[160];
        snprintf(head, sizeof(head),
                 "HTTP/1.1 403 Forbidden\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",
                 strlen(body));
        sendAll(fd, head, strlen(head));
        sendAll(fd, body, strlen(body));
        close(fd);
        return;
    }

    if (path == "/" || path.rfind("/?k=", 0) == 0 || path.rfind("/index", 0) == 0) {
        std::string page = webPage(g_token);
        char head[320];
        snprintf(head, sizeof(head),
                 "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\n"
                 "Content-Length: %zu\r\nCache-Control: no-store\r\n"
                 "Connection: close\r\n\r\n", page.size());
        sendAll(fd, head, strlen(head));
        sendAll(fd, page.data(), page.size());
        close(fd);
        return;
    }

    // ---- 实时 HLS：/live.m3u8?ch=front 与 /live/<ch>/<seq>.ts ----
    if (path.rfind("/live.m3u8", 0) == 0) {
        ALOGI("dashcamd: http live playlist %s", path.c_str());
        g_hlsLastReqMs.store(monoNs() / 1000000LL);
        std::string ch = "front";
        size_t c = path.find("ch=");
        if (c != std::string::npos) {
            ch = path.substr(c + 3);
            size_t amp = ch.find('&');
            if (amp != std::string::npos) ch = ch.substr(0, amp);
        }
        int idx = -1;
        for (int i = 0; i < NCH; i++) if (ch == kNames[i]) { idx = i; break; }
        std::string body = "#EXTM3U\n#EXT-X-VERSION:3\n";
        if (idx >= 0) {
            HlsChan& h = g_hls[idx];
            std::lock_guard<std::mutex> lk(h.mu);
            uint32_t first = h.segs.empty() ? h.nextSeq : h.segs.front().seq;
            // TARGETDURATION 必须 >= 实际分段时长（HLS 规范），否则播放器会拒绝
            int64_t maxDur = 0;
            for (const auto& sg : h.segs) if (sg.durMs > maxDur) maxDur = sg.durMs;
            int64_t target = (maxDur + 999) / 1000;
            if (target < 1) target = 1;
            body += "#EXT-X-TARGETDURATION:" + std::to_string(target) + "\n";
            body += "#EXT-X-MEDIA-SEQUENCE:" + std::to_string(first) + "\n";
            for (const auto& seg : h.segs) {
                char inf[64];
                snprintf(inf, sizeof(inf), "#EXTINF:%.3f,\n", (double)seg.durMs / 1000.0);
                body += inf;
                body += "live/" + ch + "/" + std::to_string(seg.seq) + ".ts\n";
            }
        } else {
            body += "#EXT-X-TARGETDURATION:2\n#EXT-X-MEDIA-SEQUENCE:0\n";
        }
        char head[256];
        snprintf(head, sizeof(head),
                 "HTTP/1.1 200 OK\r\nContent-Type: application/vnd.apple.mpegurl\r\n"
                 "Content-Length: %zu\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n",
                 body.size());
        sendAll(fd, head, strlen(head));
        sendAll(fd, body.data(), body.size());
        close(fd);
        return;
    }
    if (path.rfind("/live/", 0) == 0) {
        ALOGI("dashcamd: http live seg %s", path.c_str());
        g_hlsLastReqMs.store(monoNs() / 1000000LL);
        // /live/<ch>/<seq>.ts
        std::string rest = path.substr(6);
        size_t slash = rest.find('/');
        std::string ch = (slash == std::string::npos) ? rest : rest.substr(0, slash);
        size_t amp0 = ch.find('&');
        if (amp0 != std::string::npos) ch = ch.substr(0, amp0);
        uint32_t seq = 0;
        if (slash != std::string::npos) {
            std::string f = rest.substr(slash + 1);
            size_t dot = f.find(".ts");
            if (dot != std::string::npos) f = f.substr(0, dot);
            seq = (uint32_t)strtoul(f.c_str(), nullptr, 10);
        }
        int idx = -1;
        for (int i = 0; i < NCH; i++) if (ch == kNames[i]) { idx = i; break; }
        std::vector<uint8_t> data;
        if (idx >= 0) {
            HlsChan& h = g_hls[idx];
            std::lock_guard<std::mutex> lk(h.mu);
            for (const auto& seg : h.segs) {
                if (seg.seq == seq) { data = seg.data; break; }
            }
        }
        if (data.empty()) {
            const char* body = "404";
            char head[128];
            snprintf(head, sizeof(head),
                     "HTTP/1.1 404 Not Found\r\nContent-Length: 3\r\nConnection: close\r\n\r\n");
            sendAll(fd, head, strlen(head));
            sendAll(fd, body, strlen(body));
            close(fd);
            return;
        }
        char head[256];
        snprintf(head, sizeof(head),
                 "HTTP/1.1 200 OK\r\nContent-Type: video/mp2t\r\n"
                 "Content-Length: %zu\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n",
                 data.size());
        sendAll(fd, head, strlen(head));
        sendAll(fd, (const char*)data.data(), data.size());
        close(fd);
        return;
    }

    if (path.rfind("/delete?", 0) == 0) {
        std::string q = path.substr(8);
        std::string kind = "normal", prefix;
        size_t k = q.find("kind=");
        if (k != std::string::npos) kind = q.substr(k + 5, q.find('&', k) - k - 5);
        size_t pm = q.find("prefix=");
        if (pm != std::string::npos) {
            prefix = q.substr(pm + 7);
            size_t amp = prefix.find('&');
            if (amp != std::string::npos) prefix = prefix.substr(0, amp);
        }
        // 只允许时间戳格式，防目录穿越
        bool safe = !prefix.empty() && prefix.size() <= 24;
        for (char c : prefix) {
            if (!((c >= '0' && c <= '9') || c == '_')) { safe = false; break; }
        }
        int deleted = 0;
        if (safe) {
            std::string dir = (kind == "emergency" ? g_emergDir : g_dir);
            DIR* d = opendir(dir.c_str());
            if (d != nullptr) {
                struct dirent* e;
                while ((e = readdir(d)) != nullptr) {
                    std::string name = e->d_name;
                    if (name.rfind(prefix, 0) != 0) continue;
                    bool hit = isVideoName(name)
                            || (name.size() > 6 && name.substr(name.size() - 6) == ".thumb");
                    if (!hit) continue;
                    if (unlink((dir + "/" + name).c_str()) == 0) deleted++;
                }
                closedir(d);
            }
        }
        std::string body = "{\"deleted\":" + std::to_string(deleted)
                           + ",\"ok\":" + (safe ? "true" : "false") + "}";
        char head[320];
        snprintf(head, sizeof(head),
                 "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                 "Content-Length: %zu\r\nCache-Control: no-store\r\n"
                 "Connection: close\r\n\r\n", body.size());
        sendAll(fd, head, strlen(head));
        sendAll(fd, body.data(), body.size());
        close(fd);
        return;
    }

    // /frame.png?kind=&prefix=&ch=&t=  —— 全分辨率截图（解码该段第 t 秒的帧）
    // 实时截图：抓"此刻"正在编码的那一帧（不落盘、不解码历史）
    //   /snap.jpg?ch=front|rear|left|right|all
    //   all = 2x2 拼图（每格 640x400），其余为单路 1280x800
    if (path.rfind("/pano.raw", 0) == 0) {
        std::string tk;
        size_t kp = path.find("k=");
        if (kp != std::string::npos) {
            tk = path.substr(kp + 2);
            size_t amp = tk.find('&');
            if (amp != std::string::npos) tk = tk.substr(0, amp);
        }
        if (g_token.empty() || tk != g_token) {
            const char* r = "HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            sendAll(fd, r, strlen(r));
            close(fd);
            return;
        }
        g_panoDumpReq.store(true);
        const char* msg = "OK dump requested";
        std::string head = "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: "
                + std::to_string(strlen(msg)) + "\r\nConnection: close\r\n\r\n";
        sendAll(fd, head.data(), head.size());
        sendAll(fd, msg, strlen(msg));
        close(fd);
        return;
    }

    // GPU 去畸变映射表：/blindlut?side=l|r&w=760&h=475[&k=token]
    // 返回：magic "BLUT" + u16 w + u16 h + u32 reserved 之后是 w*h 个 RGBA8，
    //       R,G = 源 x（16 位），B,A = 源 y（16 位），单位 1/4 像素。
    if (path.rfind("/blindlut", 0) == 0) {
        std::string q = path.find('?') == std::string::npos ? "" : path.substr(path.find('?') + 1);
        std::string side = "l";
        int w = 760, h = 475;
        {
            size_t p1 = q.find("side=");
            if (p1 != std::string::npos) side = q.substr(p1 + 5, 1);
            size_t p2 = q.find("w=");
            if (p2 != std::string::npos) w = atoi(q.c_str() + p2 + 2);
            size_t p3 = q.find("h=");
            if (p3 != std::string::npos) h = atoi(q.c_str() + p3 + 2);
        }
        if (w < 160 || w > 1920 || h < 100 || h > 1200) {
            const char* r = "HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            sendAll(fd, r, strlen(r));
            close(fd);
            return;
        }
        int camIdx = (side == "l") ? 2 : 1;
        int view = blindViewFor(camIdx);
        int yaw = (camIdx == 2) ? g_blindYawL.load() : g_blindYawR.load();
        int pitch = blindPitchFor(camIdx);
        int roll = (camIdx == 2) ? g_blindRollL.load() : g_blindRollR.load();
        std::vector<uint8_t> body;
        int ow = 0, oh = 0;
        if (!buildBlindLutForApp(camIdx, w, h, view, yaw, pitch, roll, body, ow, oh)) {
            const char* r = "HTTP/1.1 500 Internal Server Error\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            sendAll(fd, r, strlen(r));
            close(fd);
            return;
        }
        std::vector<uint8_t> head;
        const char* magic = "BLUT";
        head.insert(head.end(), magic, magic + 4);
        head.push_back((uint8_t)(ow & 0xff));
        head.push_back((uint8_t)(ow >> 8));
        head.push_back((uint8_t)(oh & 0xff));
        head.push_back((uint8_t)(oh >> 8));
        for (int i = 0; i < 4; i++) head.push_back(0);
        char h2[192];
        snprintf(h2, sizeof(h2),
                 "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\n"
                 "Content-Length: %zu\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n",
                 head.size() + body.size());
        sendAll(fd, h2, strlen(h2));
        sendAll(fd, (const char*)head.data(), head.size());
        sendAll(fd, (const char*)body.data(), body.size());
        close(fd);
        return;
    }

    if (path.rfind("/snap.jpg", 0) == 0 || path.rfind("/snap?", 0) == 0) {
        std::string q = path.substr(path.find('?') == std::string::npos ? path.size()
                                                                       : path.find('?') + 1);
        std::string chName = "front";
        size_t ck = q.find("ch=");
        if (ck != std::string::npos) {
            size_t b = ck + 3, e = q.find('&', b);
            chName = q.substr(b, e == std::string::npos ? std::string::npos : e - b);
        }
        int mask = 0;
        if (chName == "all" || chName == "4" || chName == "grid") {
            mask = 0xF;
        } else {
            for (int i = 0; i < NCH; i++) {
                if (chName == kNames[i]) { mask = 1 << i; break; }
            }
            if (mask == 0) mask = 1;   // 默认 front
        }
        {
            std::lock_guard<std::mutex> lk(g_snapMu);
            g_snapDone.store(0);
        }
        g_snapReq.store(mask);
        {
            std::unique_lock<std::mutex> lk(g_snapMu);
            g_snapCv.wait_for(lk, std::chrono::milliseconds(900),
                              [&] { return (g_snapDone.load() & mask) == mask; });
        }
        if ((g_snapDone.load() & mask) != mask) {
            const char* msg = "画面还没就绪（可能在暂停/切段），稍后再试";
            std::string head = "HTTP/1.1 503 Service Unavailable\r\nContent-Type: text/plain; charset=utf-8\r\nContent-Length: "
                    + std::to_string(strlen(msg)) + "\r\nConnection: close\r\n\r\n";
            sendAll(fd, head.data(), head.size());
            sendAll(fd, msg, strlen(msg));
            close(fd);
            return;
        }
        std::vector<uint8_t> jpg;
        if (mask == 0xF) {
            // 2x2 拼图是 1280x800：高度必须用单路 CH_H，不能用全景帧的 CAM_H(3200)，
            // 否则下面会多出 2400 行黑色画布（飞书「截图」就是这么发现的黑边）。
            const int W = CAM_W, H = CH_H;
            const int tw = W / 2, th = CH_H / 2;
            std::vector<uint8_t> grid((size_t)W * H * 3, 16);
            // 和导出/App 预览一致：左上=前 右上=右 左下=左 右下=后（cam→槽位）
            static const int kSnapSlot[4] = {3, 1, 2, 0};
            std::lock_guard<std::mutex> lk(g_snapMu);
            for (int cam = 0; cam < 4; cam++) {
                const std::vector<uint8_t>& src = g_snapRgb[cam];
                if (src.size() < (size_t)CAM_W * CH_H * 3) continue;
                const int slot = kSnapSlot[cam];
                int ox = (slot % 2) * tw, oy = (slot / 2) * th;
                for (int y = 0; y < th; y++) {
                    for (int x = 0; x < tw; x++) {
                        size_t si = ((size_t)(y * 2) * CAM_W + x * 2) * 3;
                        size_t di = ((size_t)(oy + y) * W + (ox + x)) * 3;
                        grid[di + 0] = src[si + 0];
                        grid[di + 1] = src[si + 1];
                        grid[di + 2] = src[si + 2];
                    }
                }
            }
            jpegMem(grid.data(), W, H, 85, jpg);
        } else {
            int cam = 0;
            for (int i = 0; i < NCH; i++) if (mask & (1 << i)) { cam = i; break; }
            std::lock_guard<std::mutex> lk(g_snapMu);
            jpegMem(g_snapRgb[cam].data(), CAM_W, CH_H, 85, jpg);
        }
        if (jpg.empty()) {
            const char* r = "HTTP/1.1 500 Internal Server Error\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            sendAll(fd, r, strlen(r));
            close(fd);
            return;
        }
        char head[192];
        snprintf(head, sizeof(head),
                 "HTTP/1.1 200 OK\r\nContent-Type: image/jpeg\r\nContent-Length: %zu\r\n"
                 "Cache-Control: no-store\r\nConnection: close\r\n\r\n", jpg.size());
        sendAll(fd, head, strlen(head));
        sendAll(fd, (const char*)jpg.data(), jpg.size());
        close(fd);
        return;
    }

    // 实时 MJPEG 流：手机页面里一个 <img> 就能看，不用反复点截图。
    //   /live.mjpg?ch=front&fps=5&q=60&w=640
    // 每帧复用 /snap.jpg 的抓帧路径；没人连的时候完全不抓帧（零开销）。
    if (path.rfind("/live.mjpg", 0) == 0 || path.rfind("/live?", 0) == 0) {
        std::string q = path.substr(path.find('?') == std::string::npos ? path.size()
                                                                       : path.find('?') + 1);
        auto qp = [&q](const char* key, std::string& out) {
            size_t k = q.find(std::string(key) + "=");
            if (k == std::string::npos) return;
            size_t b = k + strlen(key) + 1, e = q.find('&', b);
            out = q.substr(b, e == std::string::npos ? std::string::npos : e - b);
        };
        std::string chName = "front", fpsStr = "5", qStr = "60", wStr = "640";
        qp("ch", chName);
        qp("fps", fpsStr);
        qp("q", qStr);
        qp("w", wStr);
        int mask = 0;
        for (int i = 0; i < NCH; i++) if (chName == kNames[i]) { mask = 1 << i; break; }
        if (mask == 0) mask = 1;
        int fps = atoi(fpsStr.c_str());
        if (fps < 1) fps = 1;
        if (fps > 10) fps = 10;
        int quality = atoi(qStr.c_str());
        if (quality < 30) quality = 30;
        if (quality > 90) quality = 90;
        int wantW = atoi(wStr.c_str());
        int factor = (wantW <= 320) ? 4 : 2;
        int tw = CAM_W / factor, th = CH_H / factor;
        int frameMs = 1000 / fps;

        const char* hdr =
                "HTTP/1.1 200 OK\r\nContent-Type: multipart/x-mixed-replace; boundary=frame\r\n"
                "Cache-Control: no-store\r\nConnection: close\r\n\r\n";
        if (!sendAllOk(fd, hdr, strlen(hdr))) { close(fd); return; }
        ALOGI("dashcamd: live stream start ch=%s fps=%d q=%d %dx%d",
              chName.c_str(), fps, quality, tw, th);

        static std::atomic<int> liveClients{0};
        liveClients.fetch_add(1);
        char partHdr[96];
        int frames = 0;
        while (g_running.load()) {
            int64_t t0 = monoNs();
            // 抓一帧（和 /snap.jpg 共用请求位图；多个流客户端串行抓）
            static std::mutex liveCapMu;
            std::vector<uint8_t> rgb;
            bool got = false;
            {
                std::lock_guard<std::mutex> lk(liveCapMu);
                {
                    std::lock_guard<std::mutex> sl(g_snapMu);
                    g_snapDone.store(0);
                }
                g_snapReq.store(mask);
                {
                    std::unique_lock<std::mutex> lk2(g_snapMu);
                    g_snapCv.wait_for(lk2, std::chrono::milliseconds(700),
                                      [&] { return (g_snapDone.load() & mask) != 0; });
                }
                if ((g_snapDone.load() & mask) != 0) {
                    int cam = 0;
                    for (int i = 0; i < NCH; i++) if (mask & (1 << i)) { cam = i; break; }
                    std::lock_guard<std::mutex> sl(g_snapMu);
                    rgb = g_snapRgb[cam];      // 拷一份，编码在锁外做
                    got = rgb.size() >= (size_t)CAM_W * CH_H * 3;
                }
            }
            if (!got) {
                usleep(200 * 1000);
                continue;
            }
            // 下采样：factor x factor 取平均
            std::vector<uint8_t> small((size_t)tw * th * 3);
            for (int y = 0; y < th; y++) {
                for (int x = 0; x < tw; x++) {
                    int r = 0, g = 0, b = 0;
                    for (int dy = 0; dy < factor; dy++) {
                        const uint8_t* row = &rgb[((size_t)(y * factor + dy) * CAM_W + x * factor) * 3];
                        for (int dx = 0; dx < factor; dx++) {
                            r += row[dx * 3 + 0];
                            g += row[dx * 3 + 1];
                            b += row[dx * 3 + 2];
                        }
                    }
                    int n = factor * factor;
                    size_t o = ((size_t)y * tw + x) * 3;
                    small[o + 0] = (uint8_t)(r / n);
                    small[o + 1] = (uint8_t)(g / n);
                    small[o + 2] = (uint8_t)(b / n);
                }
            }
            std::vector<uint8_t> jpg;
            if (!jpegMem(small.data(), tw, th, quality, jpg) || jpg.empty()) {
                usleep(200 * 1000);
                continue;
            }
            snprintf(partHdr, sizeof(partHdr),
                     "--frame\r\nContent-Type: image/jpeg\r\nContent-Length: %zu\r\n\r\n",
                     jpg.size());
            if (!sendAllOk(fd, partHdr, strlen(partHdr)) ||
                !sendAllOk(fd, jpg.data(), jpg.size()) ||
                !sendAllOk(fd, "\r\n", 2)) {
                break;   // 客户端断了
            }
            frames++;
            if (frames == 1 || frames % 100 == 0) {
                ALOGI("dashcamd: live stream ch=%s frames=%d clients=%d",
                      chName.c_str(), frames, liveClients.load());
            }
            int64_t used = (monoNs() - t0) / 1000000;
            if (used < frameMs) usleep((useconds_t)((frameMs - used) * 1000));
        }
        liveClients.fetch_sub(1);
        ALOGI("dashcamd: live stream end ch=%s frames=%d clients=%d",
              chName.c_str(), frames, liveClients.load());
        close(fd);
        return;
    }

    if (path.rfind("/frame.png", 0) == 0) {
        std::string q = path.substr(10);
        std::string kind = "normal", prefix, chName = "front", tStr = "1";
        auto param = [&q](const char* key, std::string& out) {
            size_t k = q.find(std::string(key) + "=");
            if (k == std::string::npos) return;
            size_t b = k + strlen(key) + 1;
            size_t e = q.find('&', b);
            out = q.substr(b, e == std::string::npos ? std::string::npos : e - b);
        };
        param("kind", kind);
        param("prefix", prefix);
        param("ch", chName);
        param("t", tStr);

        bool safe = !prefix.empty() && prefix.size() <= 24;
        for (char c : prefix) if (!((c >= '0' && c <= '9') || c == '_')) safe = false;
        if (!safe) {
            const char* r = "HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            sendAll(fd, r, strlen(r));
            close(fd);
            return;
        }
        if (chName != "rear" && chName != "right" && chName != "left") chName = "front";

        int t = atoi(tStr.c_str());
        if (t < 0) t = 0;
        if (t > 60) t = 60;
        const int fps = 25;
        int wantFrame = t * fps;

        std::string dir = (kind == "emergency" ? g_emergDir : g_dir);
        std::string src;
        if (!findSegmentH264(dir, prefix, chName, src)) {
            const char* r = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            sendAll(fd, r, strlen(r));
            close(fd);
            return;
        }

        std::string fmt = "jpeg", qStr = "85";
        param("fmt", fmt);
        param("q", qStr);
        int quality = atoi(qStr.c_str());
        if (quality < 40) quality = 40;
        if (quality > 95) quality = 95;
        const bool wantJpeg = (fmt != "png");

        std::string cacheDir = "/data/local/tmp/dashcam_frames";
        mkdir(cacheDir.c_str(), 0777);
        std::string png = cacheDir + "/" + prefix + "_" + chName + "_" + std::to_string(t) +
                          (wantJpeg ? ("_q" + std::to_string(quality) + ".jpg") : ".png");
        struct stat st{};
        if (stat(png.c_str(), &st) != 0 || st.st_size == 0) {
            std::vector<uint8_t> rgb;
            int w = 0, h = 0;
            std::string err;
            {
                std::lock_guard<std::mutex> lk(g_frameMu);
                bool ok = decodeH264Frame(src, wantFrame, rgb, w, h, err);
            }
            if (!rgb.empty() && w > 0 && h > 0) {
                bool wrote = false;
                if (wantJpeg) wrote = writeJpeg(png, w, h, rgb.data(), quality);
                if (!wrote && wantJpeg) {
                    // JPEG 不可用就退回 PNG，保证功能不断
                    png = cacheDir + "/" + prefix + "_" + chName + "_" + std::to_string(t) + ".png";
                    wrote = writePng(png, w, h, rgb);
                } else if (!wrote) {
                    wrote = writePng(png, w, h, rgb);
                }
                if (!wrote) ALOGW("dashcamd: frame write failed for %s", prefix.c_str());
            } else {
                ALOGW("dashcamd: frame decode failed %s ch=%s t=%d: %s",
                      prefix.c_str(), chName.c_str(), t, err.c_str());
            }
        }
        if (stat(png.c_str(), &st) == 0 && st.st_size > 0) {
            const char* mime = (png.size() > 4 && png.compare(png.size() - 4, 4, ".jpg") == 0)
                             ? "image/jpeg" : "image/png";
            ALOGI("dashcamd: frame %s ch=%s t=%ds %s", prefix.c_str(), chName.c_str(), t, mime);
            serveFile(fd, png, range, mime);
        } else {
            const char* msg = "frame decode failed";
            std::string head = "HTTP/1.1 500 Internal Server Error\r\nContent-Type: text/plain\r\nContent-Length: "
                             + std::to_string(strlen(msg)) + "\r\nConnection: close\r\n\r\n";
            sendAll(fd, head.data(), head.size());
            sendAll(fd, msg, strlen(msg));
        }
        close(fd);
        return;
    }

    if (path.rfind("/botcfg", 0) == 0 && (path.size() == 7 || path[7] == '?' || path[7] == '/')) {
        if (method == "POST") serveBotCfgPost(fd, postBody);
        else serveBotCfgGet(fd);
        return;
    }

    if (path.rfind("/log", 0) == 0 && (path.size() == 4 || path[4] == '?' || path[4] == '/')) {
        serveLog(fd);
        return;
    }

    if (path.rfind("/thumb1.png", 0) == 0) {
        std::string q = path.substr(11);
        std::string kind = "normal", prefix, chName = "front";
        size_t k = q.find("kind=");
        if (k != std::string::npos) kind = q.substr(k + 5, q.find('&', k) - k - 5);
        size_t pm = q.find("prefix=");
        if (pm != std::string::npos) {
            prefix = q.substr(pm + 7);
            size_t amp = prefix.find('&');
            if (amp != std::string::npos) prefix = prefix.substr(0, amp);
        }
        size_t cm = q.find("ch=");
        if (cm != std::string::npos) {
            chName = q.substr(cm + 3);
            size_t amp = chName.find('&');
            if (amp != std::string::npos) chName = chName.substr(0, amp);
        }
        int wantW = 0;      // &w=64 → 低清占位图
        size_t wm = q.find("w=");
        if (wm != std::string::npos) wantW = atoi(q.c_str() + wm + 2);
        bool safe = !prefix.empty() && prefix.size() <= 24;
        for (char c : prefix) if (!((c >= '0' && c <= '9') || c == '_')) safe = false;
        int chIdx = 3;   // front
        if (chName == "rear") chIdx = 0;
        else if (chName == "right") chIdx = 1;
        else if (chName == "left") chIdx = 2;
        if (!safe) { close(fd); return; }
        std::string dir = (kind == "emergency" ? g_emergDir : g_dir);
        std::string cacheDir = g_dir + "/.thumbs";
        mkdir(cacheDir.c_str(), 0777);
        if (access(cacheDir.c_str(), W_OK) != 0) cacheDir = "/data/local/tmp/dashcam_thumbs";
        mkdir(cacheDir.c_str(), 0777);
        std::string png = cacheDir + "/" + prefix + "_" + chName
                + (wantW > 0 ? ("_" + std::to_string(wantW)) : "") + ".png";
        struct stat sa{}, sb{};
        bool need = stat(png.c_str(), &sb) != 0 || sb.st_size == 0;
        if (!need && stat((dir + "/" + prefix + ".thumb").c_str(), &sa) == 0
                && sb.st_mtime < sa.st_mtime) {
            need = true;
        }
        if (need) {
            bool ok = wantW > 0
                    ? thumbToPngOneScaled(dir + "/" + prefix + ".thumb", png, chIdx, wantW)
                    : thumbToPngOne(dir + "/" + prefix + ".thumb", png, chIdx);
            if (!ok) {
                ALOGW("dashcamd: thumb build failed for %s (ch=%s)", prefix.c_str(), chName.c_str());
                close(fd);
                return;
            }
        }
        serveFile(fd, png, range, "image/png");
        return;
    }

    if (path.rfind("/thumb.png", 0) == 0) {
        std::string q = path.substr(10);
        std::string kind = "normal", prefix;
        size_t k = q.find("kind=");
        if (k != std::string::npos) kind = q.substr(k + 5, q.find('&', k) - k - 5);
        size_t pm = q.find("prefix=");
        if (pm != std::string::npos) {
            prefix = q.substr(pm + 7);
            size_t amp = prefix.find('&');
            if (amp != std::string::npos) prefix = prefix.substr(0, amp);
        }
        bool safe = !prefix.empty() && prefix.size() <= 24;
        for (char c : prefix) if (!((c >= '0' && c <= '9') || c == '_')) safe = false;
        if (!safe) { close(fd); return; }
        std::string dir = (kind == "emergency" ? g_emergDir : g_dir);
        std::string cacheDir = g_dir + "/.thumbs";
        mkdir(cacheDir.c_str(), 0777);
        if (access(cacheDir.c_str(), W_OK) != 0) cacheDir = "/data/local/tmp/dashcam_thumbs";
        mkdir(cacheDir.c_str(), 0777);
        std::string png = cacheDir + "/" + prefix + ".png";
        struct stat sa{}, sb{};
        bool need = stat(png.c_str(), &sb) != 0 || sb.st_size == 0;
        if (!need && stat((dir + "/" + prefix + ".thumb").c_str(), &sa) == 0
                && sb.st_mtime < sa.st_mtime) {
            need = true;
        }
        if (need) {
            if (!thumbToPng(dir + "/" + prefix + ".thumb", png)) {
                ALOGW("dashcamd: thumb 2x2 build failed for %s", prefix.c_str());
                close(fd);
                return;
            }
        }
        serveFile(fd, png, range, "image/png");
        return;
    }

    if (path.rfind("/qr.png", 0) == 0) {
        std::string url = "http://" + lanIp() + ":" + std::to_string(g_httpPort.load())
                          + "/?k=" + g_token;
        // u=<urlencode(text)>：给任意内容画二维码（导出的 MP4 下载地址用它）
        size_t up = path.find("u=");
        if (up != std::string::npos) {
            std::string raw = path.substr(up + 2);
            size_t amp = raw.find('&');
            if (amp != std::string::npos) raw = raw.substr(0, amp);
            std::string dec = urlDecodeStr(raw);
            if (!dec.empty() && dec.size() < 900) url = dec;
        }
        // 直接在内存生成并发送：某些车机 SELinux 不允许 HAL 域写 /data/local/tmp，
        // 以前写文件失败会导致二维码出不来
        static std::string lastUrl;
        static std::vector<uint8_t> lastPng;
        if (url != lastUrl || lastPng.empty()) {
            lastPng = makeQrPngMem(url);
            if (!lastPng.empty()) {
                lastUrl = url;
                ALOGI("dashcamd: qr regenerated for %s (%zu bytes)", url.c_str(), lastPng.size());
            }
        }
        if (lastPng.empty()) {
            const char* msg = "QR generation failed";
            std::string head = "HTTP/1.1 500 Internal Server Error\r\nContent-Type: text/plain\r\nContent-Length: "
                    + std::to_string(strlen(msg)) + "\r\nConnection: close\r\n\r\n";
            sendAll(fd, head.data(), head.size());
            sendAll(fd, msg, strlen(msg));
            close(fd);
            return;
        }
        std::string head = "HTTP/1.1 200 OK\r\nContent-Type: image/png\r\nContent-Length: "
                + std::to_string(lastPng.size()) + "\r\nCache-Control: no-store\r\n"
                + "Connection: close\r\n\r\n";
        sendAll(fd, head.data(), head.size());
        sendAll(fd, lastPng.data(), lastPng.size());
        close(fd);
        return;
    }

    if (path.rfind("/dl?", 0) == 0 || path.rfind("/mp4?", 0) == 0) {
        bool asDownload = path.rfind("/dl?", 0) == 0;
        std::string q = path.substr(5);
        std::string kind = "normal", name;
        size_t k = q.find("kind=");
        if (k != std::string::npos) kind = q.substr(k + 5, q.find('&', k) - k - 5);
        bool webMode = false;
        {
            size_t wp = q.find("web=");
            if (wp != std::string::npos && wp + 4 < q.size() && q[wp + 4] == '1') webMode = true;
        }
        size_t nm = q.find("name=");
        if (nm != std::string::npos) {
            name = q.substr(nm + 5);
            size_t amp = name.find('&');
            if (amp != std::string::npos) name = name.substr(0, amp);
        }
        if (!safeName(name)) { send400(fd); close(fd); return; }
        std::string src = (kind == "emergency" ? g_emergDir : g_dir) + "/" + name;
        struct stat stSrc = {};
        if (stat(src.c_str(), &stSrc) != 0) {
            const char* msg = "找不到这段录像";
            std::string head = "HTTP/1.1 404 Not Found\r\nContent-Type: text/plain; charset=utf-8\r\nContent-Length: "
                    + std::to_string(strlen(msg)) + "\r\nConnection: close\r\n\r\n";
            sendAll(fd, head.data(), head.size());
            sendAll(fd, msg, strlen(msg));
            close(fd);
            return;
        }

        // 新格式：源文件本身就是 fMP4，直接按 Range 流式返回，不再转封装。
        if (isMp4Name(name)) {
            std::string disp;
            if (asDownload) {
                std::string fn = name;
                disp = "attachment; filename=\"" + fn + "\"";
            }
            // 网页（手机浏览器/相册）播不了分片 MP4：web=1 时先转成普通 MP4 再发。
            // 正在录的分段跳过（文件还在长，转了也会立刻过期）。
            if (webMode && time(nullptr) - (long)stSrc.st_mtime >= 5) {
                const std::string key = src + "|" + std::to_string((long long)stSrc.st_size)
                        + "|" + std::to_string((long long)stSrc.st_mtime);
                std::shared_ptr<std::vector<uint8_t>> buf;
                {
                    std::lock_guard<std::mutex> lk(g_webMu);
                    auto it = g_webCache.find(key);
                    if (it != g_webCache.end()) buf = it->second;
                }
                if (!buf) {
                    auto v = std::make_shared<std::vector<uint8_t>>();
                    if (mp4ToProgressive(src, *v)) {
                        std::lock_guard<std::mutex> lk(g_webMu);
                        auto it = g_webCache.find(key);
                        if (it != g_webCache.end()) {
                            buf = it->second;
                        } else {
                            while (g_webBytes + v->size() > kWebMaxBytes && !g_webOrder.empty()) {
                                const std::string oldKey = g_webOrder.front();
                                g_webOrder.pop_front();
                                auto oit = g_webCache.find(oldKey);
                                if (oit != g_webCache.end()) {
                                    g_webBytes -= oit->second->size();
                                    g_webCache.erase(oit);
                                }
                            }
                            g_webCache[key] = v;
                            g_webOrder.push_back(key);
                            g_webBytes += v->size();
                            buf = v;
                            ALOGI("dashcamd: web mp4 %s (%zu MB, entries=%zu)",
                                  name.c_str(), v->size() >> 20, g_webCache.size());
                        }
                    } else {
                        ALOGI("dashcamd: web mp4 failed, serve fMP4: %s", name.c_str());
                    }
                }
                if (buf) {
                    sendBufRange(fd, *buf, range, disp.empty() ? nullptr : disp.c_str());
                    close(fd);
                    return;
                }
            }
            // 早期版本录的分段没有 sidx、时长为 0（moov 里也没有 mehd）：
            // 直接发出去播放器就不能拖、总长也读不准。首次播放时在内存里重排一次，之后走缓存。
            if (!mp4SeekReady(src, stSrc)) {
                const std::string key = src + "|" + std::to_string((long long)stSrc.st_size)
                        + "|" + std::to_string((long long)stSrc.st_mtime);
                std::shared_ptr<std::vector<uint8_t>> buf;
                {
                    std::lock_guard<std::mutex> lk(g_fixMu);
                    auto it = g_fixCache.find(key);
                    if (it != g_fixCache.end()) buf = it->second;
                }
                if (!buf) {
                    // 构建放在锁外：四路同时打开时能并行重排，不会一个等一个
                    auto v = std::make_shared<std::vector<uint8_t>>();
                    if (mp4RepairFile(src, *v)) {
                        std::lock_guard<std::mutex> lk(g_fixMu);
                        auto it = g_fixCache.find(key);
                        if (it != g_fixCache.end()) {
                            buf = it->second;               // 并发的另一路已经建好了
                        } else {
                            while (g_fixBytes + v->size() > kFixMaxBytes && !g_fixOrder.empty()) {
                                const std::string oldKey = g_fixOrder.front();
                                g_fixOrder.pop_front();
                                auto oit = g_fixCache.find(oldKey);
                                if (oit != g_fixCache.end()) {
                                    g_fixBytes -= oit->second->size();
                                    g_fixCache.erase(oit);
                                }
                            }
                            g_fixCache[key] = v;
                            g_fixOrder.push_back(key);
                            g_fixBytes += v->size();
                            buf = v;
                            ALOGI("dashcamd: fmp4 fix %s (%zu MB, entries=%zu, total=%zu MB)",
                                  name.c_str(), v->size() >> 20, g_fixCache.size(), g_fixBytes >> 20);
                        }
                    } else {
                        ALOGI("dashcamd: fmp4 fix failed, serve as-is: %s", name.c_str());
                    }
                }
                if (buf) {
                    sendBufRange(fd, *buf, range, disp.empty() ? nullptr : disp.c_str());
                    close(fd);
                    return;
                }
            }
            serveFile(fd, src, range, "video/mp4", disp.empty() ? nullptr : disp.c_str());
            close(fd);
            return;
        }

        // 转封装结果放内存，不再写 /data/local/tmp：
        // 部分车机 SELinux 不允许 HAL 域写该目录，写失败会导致播放器收到空响应
        // 转封装结果缓存：按「文件名|大小|mtime」存最近几路（回放要同时开四路）。
        //
        // 以前是单槽 + "转换完先放锁、再取 bufRef" —— 两个请求并发时，
        // A 转完 front 放锁，B 立刻转 left 覆盖 mp4Buf，A 再取到的就是 left 的数据，
        // 于是回放里两路显示同一画面（退出重进、赶上不同时序就好了）。
        // 现在**在同一把锁里把结果取出来**，并且多存几路避免反复转封装。
        static std::mutex mp4Mu;
        static std::map<std::string, std::shared_ptr<std::vector<uint8_t>>> mp4Cache;
        static size_t mp4CacheBytes = 0;
        const size_t kMp4CacheMaxBytes = 160u * 1024 * 1024;   // 约 5 段 1080p/60s
        std::string key = src + "|" + std::to_string((long long)stSrc.st_size)
                + "|" + std::to_string((long long)stSrc.st_mtime);

        std::shared_ptr<std::vector<uint8_t>> bufRef;
        {
            std::lock_guard<std::mutex> lk(mp4Mu);
            auto it = mp4Cache.find(key);
            if (it == mp4Cache.end()) {
                auto tmp = std::make_shared<std::vector<uint8_t>>();
                if (!h264ToMp4(src, *tmp, 1280, 800, 25)) {
                    const char* msg = "这段还没录完或缺少关键帧，稍后再试";
                    std::string head = "HTTP/1.1 503 Service Unavailable\r\nContent-Type: text/plain; charset=utf-8\r\nContent-Length: "
                            + std::to_string(strlen(msg)) + "\r\nConnection: close\r\n\r\n";
                    sendAll(fd, head.data(), head.size());
                    sendAll(fd, msg, strlen(msg));
                    close(fd);
                    return;
                }
                if (mp4CacheBytes + tmp->size() > kMp4CacheMaxBytes) {
                    ALOGI("dashcamd: mp4 cache clear (%zu MB)", mp4CacheBytes >> 20);
                    mp4Cache.clear();
                    mp4CacheBytes = 0;
                }
                mp4Cache[key] = tmp;
                mp4CacheBytes += tmp->size();
                ALOGI("dashcamd: mp4 cache +%s (%zu MB, entries=%zu)",
                      name.c_str(), tmp->size() >> 20, mp4Cache.size());
                it = mp4Cache.find(key);
            }
            bufRef = it->second;      // 同一把锁里取，绝不会拿到别路的
        }
        if (!bufRef) { close(fd); return; }
        {
            const std::vector<uint8_t>& mp4Buf = *bufRef;
            long long total = (long long)mp4Buf.size();
            long long start = 0, end = total - 1;
            bool partial = false;
            if (range.rfind("bytes=", 0) == 0) {
                long long a = 0, b = -1;
                if (sscanf(range.c_str() + 6, "%lld-%lld", &a, &b) >= 1) {
                    start = a;
                    if (b >= 0) end = b;
                    partial = true;
                }
            }
            if (start > end || start >= total) {
                const char* r = "HTTP/1.1 416 Range Not Satisfiable\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
                sendAll(fd, r, strlen(r));
                close(fd);
                return;
            }
            long long len = end - start + 1;
            std::string head = std::string("HTTP/1.1 ") + (partial ? "206 Partial Content" : "200 OK")
                    + "\r\nContent-Type: video/mp4"
                    + "\r\nContent-Length: " + std::to_string(len)
                    + "\r\nAccept-Ranges: bytes\r\nCache-Control: no-store\r\n";
            if (partial) {
                head += "Content-Range: bytes " + std::to_string(start) + "-"
                        + std::to_string(end) + "/" + std::to_string(total) + "\r\n";
            }
            if (asDownload) {
                std::string fn = name;
                if (fn.size() > 5) fn = fn.substr(0, fn.size() - 5);
                head += "Content-Disposition: attachment; filename=\"" + fn + ".mp4\"\r\n";
            }
            head += "Connection: close\r\n\r\n";
            ALOGI("dashcamd: /mp4 %s range='%s' partial=%d send=%lld of %lld",
                  name.c_str(), range.c_str(), partial ? 1 : 0, len, total);
            sendAll(fd, head.data(), head.size());
            sendAll(fd, mp4Buf.data() + start, (size_t)len);
        }
        close(fd);
        return;
    }

    {
        char peerip[32] = {0};
        inet_ntop(AF_INET, &peer.sin_addr, peerip, sizeof(peerip));
        std::string ua = "-";
        size_t up = request.find("User-Agent: ");
        if (up == std::string::npos) up = request.find("user-agent: ");
        if (up != std::string::npos) {
            size_t e2 = request.find("\r\n", up);
            ua = request.substr(up + 12, e2 - up - 12).substr(0, 80);
        }
        ALOGI("dashcamd: http %s from %s range=%s ua=%s", path.c_str(), peerip,
              range.empty() ? "-" : range.c_str(), ua.c_str());
    }

    // 导出：/export?prefixes=… 新建；/export/<id> 进度；/export/<id>.mp4 下载
    if (expRoute(fd, path, range)) return;

    if (path.rfind("/status", 0) == 0) {
        std::string body = statusText();
        char head[256];
        snprintf(head, sizeof(head),
                 "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\n"
                 "Content-Length: %zu\r\nConnection: close\r\n\r\n", body.size());
        sendAll(fd, head, strlen(head));
        sendAll(fd, body.data(), body.size());
        close(fd);
        return;
    }

    if (path.rfind("/list", 0) == 0) {
        long long total = 0, freeB = 0;
        std::string mount = findUsbMount();
        if (g_storagePref == "usb" && !mount.empty()) {
            struct statvfs vfs = {};
            if (statvfs(mount.c_str(), &vfs) == 0) {
                total = (long long)vfs.f_blocks * vfs.f_frsize;
                freeB = (long long)vfs.f_bavail * vfs.f_frsize;
            }
        }
        std::string body = "{\"storage\":\"" + g_storagePref + "\",\"usbtotal\":" +
                           std::to_string(total) + ",\"usbfree\":" + std::to_string(freeB) +
                           ",\"normal\":" + listJson(g_dir, "normal") +
                           ",\"emergency\":" + listJson(g_emergDir, "emergency") + "}";
        char head[320];
        snprintf(head, sizeof(head),
                 "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                 "Content-Length: %zu\r\nCache-Control: no-store\r\n"
                 "Connection: close\r\n\r\n", body.size());
        sendAll(fd, head, strlen(head));
        sendAll(fd, body.data(), body.size());
    } else if (path.rfind("/thumb?", 0) == 0) {
        std::string q = path.substr(7);
        std::string kind = "normal", prefix;
        size_t k = q.find("kind=");
        if (k != std::string::npos) kind = q.substr(k + 5, q.find('&', k) - k - 5);
        size_t nm = q.find("prefix=");
        if (nm != std::string::npos) {
            prefix = q.substr(nm + 7);
            size_t amp = prefix.find('&');
            if (amp != std::string::npos) prefix = prefix.substr(0, amp);
        }
        if (!safeName(prefix)) { send400(fd); close(fd); return; }
        std::string file = (kind == "emergency" ? g_emergDir : g_dir) + "/" + prefix + ".thumb";
        serveFile(fd, file, "");
    } else if (isCtl) {
        std::string q = path.substr(5);
        std::string cmd;
        size_t c = q.find("cmd=");
        if (c != std::string::npos) {
            cmd = q.substr(c + 4);
            size_t amp = cmd.find('&');
            if (amp != std::string::npos) cmd = cmd.substr(0, amp);
        }
        std::string res;
        if (cmd.rfind("rear_mirror", 0) == 0) {
            size_t vp2 = q.find("val=");
            int v2 = (vp2 == std::string::npos) ? -1 : atoi(q.c_str() + vp2 + 4);
            if (v2 >= 0) g_rearMirror.store(v2 ? 1 : 0);
            ALOGI("dashcamd: rear_mirror -> %d", g_rearMirror.load());
            res = std::string("OK rear_mirror=") + (g_rearMirror.load() ? "1" : "0");
        } else if (cmd.rfind("setprop", 0) == 0) {
            // /ctl?cmd=setprop&id=29700243&val=1  —— 写车机属性（root 专用调试口）
            int32_t id = 0, val = 0;
            size_t ip = q.find("id=");
            size_t vp = q.find("val=");
            if (ip != std::string::npos) id = (int32_t)strtol(q.c_str() + ip + 3, nullptr, 0);
            if (vp != std::string::npos) val = (int32_t)strtol(q.c_str() + vp + 4, nullptr, 0);
            bool ok = vhalSetInt32(id, 0, val);
            char b2[96];
            snprintf(b2, sizeof(b2), "OK setprop id=0x%x val=%d ok=%d", id, val, ok ? 1 : 0);
            res = b2;
        } else {
            res = handleCtl(cmd);
        }
        ALOGI("dashcamd: ctl '%s' -> %s", cmd.c_str(), res.c_str());
        char head[160];
        snprintf(head, sizeof(head),
                 "HTTP/1.1 200 OK\r\nContent-Type: text/plain; charset=utf-8\r\n"
                 "Content-Length: %zu\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n",
                 res.size());
        sendAll(fd, head, strlen(head));
        sendAll(fd, res.data(), res.size());
    } else if (path.rfind("/get?", 0) == 0) {
        std::string q = path.substr(5);
        std::string kind = "normal", name;
        size_t k = q.find("kind=");
        if (k != std::string::npos) kind = q.substr(k + 5, q.find('&', k) - k - 5);
        size_t nm = q.find("name=");
        if (nm != std::string::npos) {
            name = q.substr(nm + 5);
            size_t amp = name.find('&');
            if (amp != std::string::npos) name = name.substr(0, amp);
        }
        if (!safeName(name)) { send400(fd); close(fd); return; }
        std::string file = (kind == "emergency" ? g_emergDir : g_dir) + "/" + name;
        serveFile(fd, file, range);
    } else {
        const char* r = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        sendAll(fd, r, strlen(r));
    }

    close(fd);
}

static void previewServerLoop() {
    setThreadName("preview");
    int srv = socket(AF_UNIX, SOCK_STREAM, 0);
    if (srv < 0) {
        ALOGE("dashcamd: preview socket failed");
        return;
    }
    struct sockaddr_un addr = {};
    addr.sun_family = AF_UNIX;
    const char* name = "dashcam_preview";
    addr.sun_path[0] = 0;  // abstract namespace
    memcpy(addr.sun_path + 1, name, strlen(name));
    socklen_t len = offsetof(struct sockaddr_un, sun_path) + 1 + strlen(name);
    unlink("/tmp/dashcam_preview");  // 无需文件，防残留
    if (bind(srv, (struct sockaddr*)&addr, len) < 0) {
        ALOGE("dashcamd: preview bind failed: %s", strerror(errno));
        close(srv);
        return;
    }
    listen(srv, 2);
    ALOGI("dashcamd: preview server listening (@%s)", name);
    while (g_previewRun.load()) {
        int fd = accept(srv, nullptr, nullptr);
        if (fd < 0) {
            usleep(200 * 1000);
            continue;
        }
        // 非阻塞：客户端不读时最多丢帧，绝不能阻塞编码线程
        int flags = fcntl(fd, F_GETFL, 0);
        fcntl(fd, F_SETFL, flags | O_NONBLOCK);
        int sndbuf = 1024 * 1024;
        setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
        ALOGI("dashcamd: preview client connected");
        int old = g_previewClient.exchange(fd);
        if (old >= 0) close(old);
    }
    close(srv);
}

// 从 1280x3200 的 YUYV 全景帧直接抽四路小图（NV12）
static void previewFromPanorama(const uint8_t* frame, std::vector<uint8_t>& out) {
    const size_t size = (size_t)PREVIEW_W * PREVIEW_H * 3 / 2;
    out.resize(size * NCH);
    const int sx = CAM_W / PREVIEW_W;      // 4
    const int syRows = CH_H / PREVIEW_H;   // 4

    for (int ch = 0; ch < NCH; ch++) {
        uint8_t* dst = out.data() + size * ch;
        uint8_t* dy = dst;
        uint8_t* duv = dst + PREVIEW_W * PREVIEW_H;

        const bool mirror = (ch == 0 && g_rearMirror.load() != 0);   // 后路：和录制保持一致
        for (int y = 0; y < PREVIEW_H; y++) {
            int panoRow = ch + (y * syRows) * 4;  // 行交错
            const uint8_t* row = frame + (size_t)panoRow * CAM_W * 2;
            for (int x = 0; x < PREVIEW_W; x++) {
                int sx2 = mirror ? (PREVIEW_W - 1 - x) : x;
                dy[y * PREVIEW_W + x] = row[(size_t)sx2 * sx * 2];
            }
        }
        for (int y = 0; y < PREVIEW_H; y += 2) {
            int panoRow = ch + (y * syRows) * 4;
            const uint8_t* row = frame + (size_t)panoRow * CAM_W * 2;
            uint8_t* o = duv + (size_t)(y / 2) * PREVIEW_W;
            for (int x = 0; x < PREVIEW_W; x += 2) {
                int sx2 = mirror ? (PREVIEW_W - 2 - x) : x;
                const uint8_t* p = row + (size_t)sx2 * sx * 2;
                o[x] = p[1];      // U
                o[x + 1] = p[3];  // V
            }
        }
    }
}

// 编码线程里调用：有客户端且到 5fps 时推一帧
static void maybeSendPreview(const uint8_t* frame) {
    int fd = g_previewClient.load();
    if (fd < 0) return;
    int64_t now = monoNs();
    if (now - g_lastPreviewNs < 200000000LL) return;  // 5fps
    g_lastPreviewNs = now;

    static std::vector<uint8_t> payload;
    previewFromPanorama(frame, payload);

    PreviewHeader h = {};
    h.magic = PREVIEW_MAGIC;
    h.width = PREVIEW_W;
    h.height = PREVIEW_H;
    h.channels = NCH;
    h.size = (uint32_t)(payload.size() / NCH);

    struct iovec iov[2];
    iov[0].iov_base = &h;
    iov[0].iov_len = sizeof(h);
    iov[1].iov_base = payload.data();
    iov[1].iov_len = payload.size();
    struct msghdr msg = {};
    msg.msg_iov = iov;
    msg.msg_iovlen = 2;

    ssize_t n = sendmsg(fd, &msg, MSG_NOSIGNAL | MSG_DONTWAIT);
    if (n < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) return;  // 客户端读得慢，丢掉这一帧
        ALOGW("dashcamd: preview send failed: %s", strerror(errno));
        int old = g_previewClient.exchange(-1);
        if (old >= 0) close(old);
        return;
    }
    // 部分写入：把剩余部分继续送完，保持帧边界
    size_t total = sizeof(h) + payload.size();
    size_t sent = (size_t)n;
    if (sent < total) {
        static std::vector<uint8_t> whole;
        whole.resize(total);
        memcpy(whole.data(), &h, sizeof(h));
        memcpy(whole.data() + sizeof(h), payload.data(), payload.size());
        int tries = 0;
        while (sent < total && tries++ < 200) {
            ssize_t m = send(fd, whole.data() + sent, total - sent, MSG_NOSIGNAL | MSG_DONTWAIT);
            if (m > 0) {
                sent += (size_t)m;
            } else if (m < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                usleep(1000);
            } else {
                ALOGW("dashcamd: preview client gone");
                int old = g_previewClient.exchange(-1);
                if (old >= 0) close(old);
                return;
            }
        }
    }
}

// SMI230ACC 通过 /dev/input/event4// SMI230ACC 通过 /dev/input/event4 以 EV_MSC/MSC_RAW 输出三轴原始值（16384 LSB/g）
static void* sensorThread(void*) {
    int fd = open("/dev/input/event4", O_RDONLY);
    if (fd < 0) {
        ALOGE("dashcamd: open accelerometer failed: %s", strerror(errno));
        return nullptr;
    }
    ALOGI("dashcamd: accelerometer ready (/dev/input/event4)");

    const float kLsbPerG = 16384.0f;
    int16_t axis[3] = {0, 0, 0};
    int idx = 0;
    int hits = 0;
    struct input_event ev;
    while (g_sensorRun.load()) {
        ssize_t n = read(fd, &ev, sizeof(ev));
        if (n != (ssize_t)sizeof(ev)) {
            usleep(100 * 1000);
            continue;
        }
        if (ev.type == EV_MSC && ev.code == MSC_RAW) {
            axis[idx % 3] = (int16_t)(ev.value & 0xffff);
            idx++;
        } else if (ev.type == EV_SYN && ev.code == SYN_REPORT) {
            idx = 0;
            // 总加速度模长（静止时约 1g = 重力）
            float gTotal = sqrtf((float)axis[0] * axis[0] + (float)axis[1] * axis[1] +
                                 (float)axis[2] * axis[2]) /
                           kLsbPerG;
            // 真正有意义的是"动态增量"：扣掉 1g 重力基线。
            // 以前直接拿总模长比阈值，静止就有 1g，设 1.8g 等于要 +0.8g 的冲击，
            // 正常过坎根本到不了 → 用户反馈"从来没触发过"。
            float dyn = gTotal - 1.0f;
            if (dyn < 0) dyn = 0;
            if (dyn > g_impactPeak.load()) g_impactPeak.store(dyn);
            if (dyn > g_impactThreshold.load()) {
                hits++;
            } else {
                if (hits > 0) hits = 0;
            }
            if (hits >= 1) {
                hits = 0;
                int64_t now = monoNs();
                if (now - g_lastEventNs > 10LL * 1000000000LL) {
                    g_lastEventNs = now;
                    g_impactMag.store(dyn * 9.80665f);
                    g_impactPending.store(true);
                    ALOGW("dashcamd: impact %.2fg (dyn) > %.2fg -> event", dyn,
                          g_impactThreshold.load());
                }
            }
        }
    }
    close(fd);
    return nullptr;
}

static void markEvent(const std::string& prefix, const char* reason);
static void closeEncoders();

// 解析 20261113_205526 这种前缀
static time_t parsePrefixTime(const std::string& prefix) {
    if (prefix.size() < 15) return 0;
    struct tm tmv = {};
    int y, mo, d, h, mi, se;
    if (sscanf(prefix.c_str(), "%4d%2d%2d_%2d%2d%2d", &y, &mo, &d, &h, &mi, &se) != 6) return 0;
    tmv.tm_year = y - 1900;
    tmv.tm_mon = mo - 1;
    tmv.tm_mday = d;
    tmv.tm_hour = h;
    tmv.tm_min = mi;
    tmv.tm_sec = se;
    tmv.tm_isdst = -1;
    return mktime(&tmv);
}

// App 在悬浮窗里点一下 -> 写 protect.req（放在内置存储，路径固定）
static void handleProtectRequest() {
    // App 重装后 UID 会变，写不进 /sdcard/DashCam；优先用 App 私有目录
    std::string req;
    const char* candidates[] = {
        "/data/media/0/Android/data/com.dashcam.viewer/files/protect.req",
        "/data/media/0/DashCam/protect.req",
    };
    for (const char* c : candidates) {
        if (access(c, F_OK) == 0) {
            req = c;
            break;
        }
    }
    if (req.empty()) return;
    {   // 幂等：删不掉文件时（SELinux 不允许删 App 目录下的文件）不要重复处理
        static std::string lastPath;
        static long long lastTs = -1;
        struct stat st{};
        long long sig = (stat(req.c_str(), &st) == 0) ? (long long)st.st_mtime * 1000 + (long long)st.st_size : -1;
        if (req == lastPath && sig == lastTs) return;
        lastPath = req;
        lastTs = sig;
    }
    ALOGI("dashcamd: protect request found at %s", req.c_str());

    long long ts = 0;
    FILE* f = fopen(req.c_str(), "r");
    if (f != nullptr) {
        if (fscanf(f, "%lld", &ts) != 1) ts = 0;
        fclose(f);
    }
    if (ts <= 0) ts = (long long)time(nullptr);
    unlink(req.c_str());

    // 标记**最近 5 段**（含正在录的那段）：按时间倒序取 5 个前缀
    const int kProtectSegs = 5;
    std::vector<std::pair<long long, std::string>> cand;
    if (DIR* d = opendir(g_dir.c_str())) {
        struct dirent* e;
        while ((e = readdir(d)) != nullptr) {
            std::string name = e->d_name;
            if (name.size() < 20 || !isVideoName(name)) continue;
            std::string prefix = name.substr(0, 15);
            time_t t = parsePrefixTime(prefix);
            if (t == 0) continue;
            if ((long long)t > ts + 120) continue;      // 不给未来时间打标
            cand.emplace_back((long long)t, prefix);
        }
        closedir(d);
    }
    std::sort(cand.begin(), cand.end(),
              [](const std::pair<long long, std::string>& a,
                 const std::pair<long long, std::string>& b) { return a.first > b.first; });
    std::set<std::string> targets;
    for (size_t i = 0; i < cand.size() && (int)targets.size() < kProtectSegs; i++) {
        targets.insert(cand[i].second);
    }
    if (targets.empty() && !g_curPrefix.empty()) targets.insert(g_curPrefix);
    int marked = 0;
    for (const auto& prefix : targets) {
        markEvent(prefix, "manual");
        marked++;
    }
    markEvent(g_curPrefix, "manual");
    ALOGI("dashcamd: manual protect done, %d segments marked", marked);
}

static std::string emergDirFor(const std::string& dir) {
    size_t pos = dir.find_last_of('/');
    if (pos == std::string::npos) return dir + "_Emergency";
    return dir.substr(0, pos) + "/DashCam_Emergency";
}

// 把一个分段的四路文件 + 事件标记移到紧急目录
static void moveSegmentToEmergency(const std::string& prefix) {
    if (prefix.empty() || g_emergDir.empty()) return;
    mkdir(g_emergDir.c_str(), 0777);
    DIR* d = opendir(g_dir.c_str());
    if (d == nullptr) return;
    std::vector<std::string> names;
    struct dirent* e;
    while ((e = readdir(d)) != nullptr) {
        std::string name = e->d_name;
        if (name.size() < 16) continue;
        if (name.compare(0, 15, prefix) != 0) continue;
        if (isVideoName(name)) names.push_back(name);
        else if (name.size() > 6 && name.substr(name.size() - 6) == ".event") names.push_back(name);
        // 关键：缩略图源文件（4 路 NV12）也要跟着搬，否则紧急段的缩略图永远生成不出来
        // （2026-11-21 实测：DashCam_Emergency 里 0 个 .thumb，时间轴上紧急段全是空白）
        else if (name.size() > 6 && name.substr(name.size() - 6) == ".thumb") names.push_back(name);
    }
    closedir(d);
    for (const auto& name : names) {
        std::string from = g_dir + "/" + name;
        std::string to = g_emergDir + "/" + name;
        if (rename(from.c_str(), to.c_str()) == 0) {
            chmod(to.c_str(), 0666);
        } else {
            ALOGW("dashcamd: move %s failed: %s", name.c_str(), strerror(errno));
        }
    }
    if (!names.empty()) ALOGI("dashcamd: segment %s moved to emergency (%zu files)",
                              prefix.c_str(), names.size());
}

// 前置声明（moveSegmentToEmergency 定义在下面时用）
static void markEvent(const std::string& prefix, const char* reason);
static void closeEncoders();

// 每段开头写一张四路小图（320x200 NV12 x4），App 直接转 Bitmap 当缩略图
static bool writeSegmentThumb(const uint8_t* frame) {
    if (g_curPrefix.empty()) return false;
    static std::vector<uint8_t> payload;
    previewFromPanorama(frame, payload);  // 4 路 x 96KB
    if (payload.size() < 4 * 96000) return false;
    std::string path = g_dir + "/" + g_curPrefix + ".thumb";
    FILE* f = fopen(path.c_str(), "wb");
    if (f == nullptr) return false;
    size_t n = fwrite(payload.data(), 1, payload.size(), f);
    fclose(f);
    if (n != payload.size()) return false;
    chmod(path.c_str(), 0666);
    ALOGI("dashcamd: thumb written for %s (%zu bytes)", g_curPrefix.c_str(), payload.size());
    return true;
}


// 看门狗：开录后长时间没有画面（vendor HAL 卡住），重启 EVS 服务让它自愈
static void writeStatusHeartbeat();

// 心跳独立线程：避免在编码线程里做文件 IO（有的车机要试 5 个路径）
static std::string runCmd(const char* cmd);
#ifdef HAVE_VHAL
static bool vhalGetInt32(int32_t prop, int32_t area, int32_t& out);
#endif

// init 服务的查状态/起停：全仓库只有 initsvc 这一个入口（19 处 setprop 拼接收进来的）
static initsvc::Ctl& ctl() {
    static initsvc::Ctl c([](const std::string& cmd) { return runCmd(cmd.c_str()); });
    return c;
}

static std::atomic<int> g_vendorEvsClients{-1};   // -1 = 还没收到过代理上报

// VHAL 推送有没有真的来过：有的车属性推送不来、只靠 get() 轮询。
// 那种车上把轮询放慢到 10 秒会让「上电后开始录制」晚最多 10 秒，所以没收到过推送就保持 2 秒。
static std::atomic<bool> g_vhalPushSeen{false};

// 叫醒编码线程（空闲时它在 g_qcv 上最多等 10 秒）。
// 任何「状态变了、需要它立刻动」的地方都要调一下，否则要等超时。
static void wakeEncodeLoop() {
    std::lock_guard<std::mutex> lk(g_qmutex);
    g_qcv.notify_all();
}

// 等厂商 360 / 倒车影像把相机拉起来。
// 判据只用代理上报的 g_vendorEvsClients（"360 真的连上相机出图了"，最准也最便宜）。
// 不再 fork `dumpsys window` 兜底：实测它一次要 1~2 秒 system_server CPU，还会持有
// WindowManager 的锁，既拖慢上电后的开相机，也会让系统周期性卡顿。
// 代价：360 一直没连上相机时会一直等到 maxSec（这是有意的上限，不是漏判）。
static bool waitVendorUiReady(int maxSec, const char* tag) {
    int64_t t0 = monoNs();
    for (;;) {
        int clients = g_vendorEvsClients.load();
        if (clients > 0) {
            ALOGI("dashcamd: %s: vendor evs client active (%d), ready after %ds", tag,
                  clients, (int)((monoNs() - t0) / 1000000000LL));
            return true;
        }
        if ((int)((monoNs() - t0) / 1000000000LL) >= maxSec) break;
        usleep(200 * 1000);
    }
    ALOGW("dashcamd: %s: vendor client not seen within %ds, continue", tag, maxSec);
    return false;
}

// 监听代理层上报（抽象 socket @dashcam_evsstate）：v=<厂商客户端数>
static void evsStateLoop() {
    setThreadName("evsstate");
    int srv = socket(AF_UNIX, SOCK_STREAM, 0);
    if (srv < 0) return;
    struct sockaddr_un addr = {};
    addr.sun_family = AF_UNIX;
    const char* name = "dashcam_evsstate";
    snprintf(addr.sun_path + 1, sizeof(addr.sun_path) - 1, "%s", name);
    socklen_t len = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + strlen(name));
    unlink("/tmp/.dashcam_evsstate");   // 抽象 socket 不需要，保险起见
    if (bind(srv, (struct sockaddr*)&addr, len) != 0) {
        ALOGW("dashcamd: evsstate bind failed: %s", strerror(errno));
        close(srv);
        return;
    }
    listen(srv, 4);
    ALOGI("dashcamd: evs state socket listening (@%s)", name);
    while (g_running.load()) {
        int fd = accept(srv, nullptr, nullptr);
        if (fd < 0) {
            usleep(200 * 1000);
            continue;
        }
        char buf[64] = {0};
        ssize_t n = read(fd, buf, sizeof(buf) - 1);
        close(fd);
        if (n <= 0) continue;
        int v = -1;
        if (sscanf(buf, "v=%d", &v) == 1) {
            int old = g_vendorEvsClients.exchange(v);
            if (old != v) ALOGI("dashcamd: vendor evs clients -> %d", v);
        }
    }
    close(srv);
}

// U 盘热插拔：设置是 usb 但当前落到了内置，就每 10 秒重试找 U 盘
static void storageWatchLoop() {
    while (g_running.load()) {
        sleep(10);
        if (g_storagePref != "usb") continue;
        if (g_dir.rfind("/mnt/", 0) == 0 || g_dir.rfind("/storage/", 0) == 0) continue;
        bool fellBack = false;
        std::string newDir = resolveDir("usb", &fellBack);
        if (!fellBack && !newDir.empty() && newDir != g_dir) {
            ALOGW("dashcamd: USB appeared -> switch storage to %s", newDir.c_str());
            g_dir = newDir;
            g_emergDir = emergDirFor(g_dir);
            g_forceNewSegment.store(true);   // 让编码线程换段
            wakeEncodeLoop();
        }
    }
}

// 上电边沿兜底：引擎该在不在时，把它拉回来。
// 背景：原 engineKeepAliveLoop 已删除（15 秒空转，见 docs/drive-track-engine.md「第一批优化」）。
// 删掉之后引擎只在两处被 ctl.start：**上电边沿**（VHAL 推送 + 轮询两条分支）和
// ctl resume/recover/evs_start。边沿漏掉的两种真实情况：
//   1) 下电时 daemon 自己 ctl.stop 了引擎，上电那一刻 daemon 正好不在（被杀/重启中）→ 没人 start；
//   2) VHAL 电源值没发生 0 -> 非 0 的跳变（已是非 0，或推送丢失后轮询首读就是非 0）→ 边沿分支不进。
// 两种结果都是 360 黑屏 + 录不了，只能重装才好。
// 这里复用既有的电源线程（不新开线程）：引擎正常时每 60 秒只多一次 getprop，
// 只有确实不在时才 fork 一次 ctl.start。
static void ensureEngineAlive() {
    if (!g_running.load()) return;
    if (g_powerMode.load() == 0) return;              // 下电状态：引擎本来就该停，别拉回来
    // 不是我们的引擎（老部署/已还原原厂）时没有这条兜底的必要，交给原厂服务自己
    if (ctl().engineService() != initsvc::kEngineService) return;
    // 组件正在被卸载/还没装上（purge 窗口、还原原厂后）：start 只会让 init 报错
    if (access("/vendor/bin/evs_proxy_standalone", F_OK) != 0) return;
    const initsvc::State st = ctl().engineState();
    if (st == initsvc::State::kNotLoaded) return;      // init 里没有这个服务（rc 没写进去/已被删）
    if (initsvc::Ctl::alive(st)) return;
    ALOGW("dashcamd: engine is %s while powered -> ctl.start (boot-edge fallback)",
          initsvc::Ctl::stateName(st));
    ctl().startEngine();
}

// 下电（INFO_ID_POWER_MODE == 0）→ 停录 + 释放相机 + 彻底停掉 EVS 服务，
// 让下次上电时从干净状态重新开始（代理和录制进程都随服务退出）
static void powerOffTick() {
    static int64_t lastPoll = 0;
    static int64_t lastEngineCheck = 0;

        // 兜底：VHAL get() 轮询（厂商属性推送不一定来；cmd car_service 在 HAL 域可能被 SELinux 拦）
        const bool slowPoll = recIdle() && g_vhalPushSeen.load();   // 没见过推送就不能放慢
        if (monoNs() - lastPoll > (slowPoll ? 10000000000LL : 2000000000LL)) {
            lastPoll = monoNs();
            int32_t raw2 = -1;
            if (vhalGetInt32(0x2970014a, 0, raw2)) {
                int v = raw2;
                // 厂商 HAL 把值放在高字节（2 -> 0x02000000），解出来
                if (v > 0xFF && (v & 0x00FFFFFF) == 0) v = (v >> 24) & 0xFF;
                if (v != g_powerMode.load()) {
                    int prev = g_powerMode.load();
                    g_powerMode.store(v);
                    ALOGI("dashcamd: power mode -> %d (was %d, vhal poll)", v, prev);
                    if (v == 0 && prev != 0) {
                        g_powerOffSeenNs.store(monoNs());
                    } else if (v != 0) {
                        g_powerOffSeenNs.store(0);
                        // 上电：立刻把 EVS HAL 拉起来。
                        // 实测（1.2.2）：下电时我们停了 HAL，上电后如果等 360 触发 lazy start，
                        // hwservicemanager 要重试约 9 秒 360 才有画面；直接 ctl.start 约 1 秒。
                        if (prev == 0) {
                            ALOGW("dashcamd: power on -> start EVS HAL eagerly, re-arm camera");
                            g_screenOff.store(false);
                            g_camWanted.store(true);
                            ctl().startEngine();
                        }
                    }
                }
            }
        }
        // 上电边沿兜底：60 秒最多一次（引擎正常时只是一次 getprop 的开销）
        if (monoNs() - lastEngineCheck > 60000000000LL) {
            lastEngineCheck = monoNs();
            ensureEngineAlive();
        }
        int64_t seen = g_powerOffSeenNs.load();
        if (seen == 0) return;
        if (monoNs() - seen < 3000000000LL) return;   // 连续 3 秒确认，避免误判
        if (g_powerMode.load() != 0) {
            g_powerOffSeenNs.store(0);
            return;
        }
        ALOGW("dashcamd: power off confirmed, stopping recording and evs service");
        g_screenOff.store(true);
        g_camWanted.store(false);
        sleep(1);                                     // 让编码器收尾
        // 实测（1.2.1）：下电保留 HAL 会让 360 的 EvsRenderEngine 卡在
        // "cameraInfo=0x2f / mLastCameraPlugedStatus=15"，之后 VIDEO_REQUEST_AVM 也不重连，
        // 360 直接黑屏。所以这里必须继续停 HAL，让下次上电从干净状态冷启动。
        ctl().stopEngine();
        sleep(3);
        g_powerOffSeenNs.store(0);
    }


// 厂商 360 卡死自愈（vendorRenderWatchdog + readProcCpuTicks + boostVendorRenderer）
// 已整体删除，原因见 docs/drive-track-engine.md「删掉"救别人"的看门狗」：
// dumpsys 单次占 system_server 1~2 秒并持有 WindowManager 锁；把厂商渲染线程提到
// nice -20 又会让一个我们控制不了的进程压过 system_server。残留字段见 g_selfHealCount。

static pid_t findProcess(const char* name) {
    char cmd[64];
    snprintf(cmd, sizeof(cmd), "pidof %s 2>/dev/null", name);
    std::string out = runCmd(cmd);
    while (!out.empty() && (out.back() == '\n' || out.back() == ' ')) out.pop_back();
    if (out.empty()) return -1;
    return (pid_t)atoi(out.c_str());
}

// 读系统属性（root 不需要额外权限）
static std::string propStr(const char* name) {
    char v[PROP_VALUE_MAX] = {0};
    int n = __system_property_get(name, v);
    if (n <= 0) return "";
    return std::string(v, (size_t)n);
}

// 读一个小文本文件的第一行（去掉换行）
static std::string readOneLine(const std::string& path) {
    FILE* f = fopen(path.c_str(), "re");
    if (f == nullptr) return "";
    char buf[128] = {0};
    std::string out;
    if (fgets(buf, sizeof(buf), f) != nullptr) out = buf;
    fclose(f);
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r' || out.back() == ' ')) out.pop_back();
    return out;
}

// 看盘上第一个扇区判断文件系统（车机只认 vfat，exFAT/NTFS 挂不上但要能认出来）
static std::string fsTypeOf(const std::string& dev) {
    int fd = open(dev.c_str(), O_RDONLY | O_NONBLOCK);
    if (fd < 0) return "";
    unsigned char b[512] = {0};
    ssize_t n = read(fd, b, sizeof(b));
    close(fd);
    if (n < 512) return "";
    if (memcmp(b + 3, "EXFAT   ", 8) == 0) return "exfat";
    if (memcmp(b + 3, "NTFS    ", 8) == 0) return "ntfs";
    if (memcmp(b + 82, "FAT32", 5) == 0) return "fat32";
    if (memcmp(b + 54, "FAT", 3) == 0) return "fat16";
    if (b[510] == 0x55 && b[511] == 0xAA) return "other";
    return "raw";
}

struct RawUsb {
    bool found = false;
    std::string dev;     // /dev/block/sdX1（有分区）或 /dev/block/sdX
    std::string volId;   // public:8,129
    std::string fs;      // fat32 / exfat / ntfs / other
};

// 找"插着但可能挂不上"的可移动盘：/sys/block/sd*/removable == 1
static RawUsb findRawUsb() {
    RawUsb r;
    DIR* d = opendir("/sys/block");
    if (d == nullptr) return r;
    struct dirent* e;
    while ((e = readdir(d)) != nullptr) {
        if (strncmp(e->d_name, "sd", 2) != 0) continue;
        std::string base = std::string("/sys/block/") + e->d_name;
        if (readOneLine(base + "/removable") != "1") continue;
        // 优先用第一个分区（vold 的 public:<major>,<minor> 指的就是分区）
        std::string node = e->d_name;
        std::string best;
        DIR* pd = opendir(base.c_str());
        if (pd != nullptr) {
            struct dirent* pe;
            while ((pe = readdir(pd)) != nullptr) {
                std::string n = pe->d_name;
                if (n.size() > node.size() && n.rfind(node, 0) == 0 &&
                    n.find_first_not_of("0123456789", node.size()) == std::string::npos) {
                    if (best.empty() || n < best) best = n;
                }
            }
            closedir(pd);
        }
        if (!best.empty()) node = best;
        r.dev = std::string("/dev/block/") + node;
        std::string devno = readOneLine(base + "/" + node + "/dev");
        if (!best.empty()) devno = readOneLine(base + "/" + best + "/dev");
        size_t c = devno.find(':');
        if (c != std::string::npos) {
            r.volId = "public:" + devno.substr(0, c) + "," + devno.substr(c + 1);
        }
        r.fs = fsTypeOf(r.dev);
        r.found = true;
        break;
    }
    closedir(d);
    return r;
}

// 有线 ADB 是否开着：persist.sys.usb.config / sys.usb.config 里有没有 adb
static bool wiredAdbOn() {
    std::string p = propStr("persist.sys.usb.config");
    std::string c = propStr("sys.usb.config");
    auto has = [](const std::string& s) { return s.find("adb") != std::string::npos; };
    return has(p) || has(c);
}

// 进程是否在跑（扫 /proc/*/comm，不 fork）
static bool procRunning(const char* name) {
    DIR* d = opendir("/proc");
    if (d == nullptr) return false;
    bool found = false;
    const size_t nlen = strlen(name);
    struct dirent* e;
    while ((e = readdir(d)) != nullptr) {
        if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
        char path[64];
        snprintf(path, sizeof(path), "/proc/%s/comm", e->d_name);
        FILE* f = fopen(path, "r");
        if (f == nullptr) continue;
        char buf[64] = {0};
        if (fgets(buf, sizeof(buf), f) != nullptr) {
            size_t n = strlen(buf);
            while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == ' ')) buf[--n] = 0;
            if (n == nlen && strncmp(buf, name, nlen) == 0) found = true;
        }
        fclose(f);
        if (found) break;
    }
    closedir(d);
    return found;
}

// 热点是否开着：hostapd 是 init 服务，直接看 init.svc.hostapd（最省事、不需要 SYS_PTRACE）；
// 拿不到该属性时再退回扫 /proc（注意：本车 /proc 是 hidepid=invisible，
// 跨 uid 的进程需要 CAP_SYS_PTRACE 才看得见，所以属性优先）。
static bool tetherOn() {
    std::string svc = propStr("init.svc.hostapd");
    if (!svc.empty()) return svc == "running";
    return procRunning("hostapd");
}

// 执行一条 root 命令，返回合并输出（最多 400 字节）
static std::string execRoot(const std::string& cmd) {
    std::string out = runCmd((cmd + " 2>&1").c_str());
    if (out.size() > 400) out = out.substr(0, 400);
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
    return out;
}

// 改 App 的 settings_app.conf 里一个 key（原子写：tmp + rename）。
// loadSettings() 每秒检查 mtime，改完把 g_lastConfCheck 清 0 立刻生效。
static bool setAppSetting(const std::string& key, const std::string& val) {
    std::string path = "/data/media/0/Android/data/com.dashcam.viewer/files/settings_app.conf";
    std::vector<std::string> lines;
    bool found = false;
    FILE* f = fopen(path.c_str(), "r");
    if (f != nullptr) {
        char buf[512];
        while (fgets(buf, sizeof(buf), f) != nullptr) {
            std::string l(buf);
            while (!l.empty() && (l.back() == '\n' || l.back() == '\r')) l.pop_back();
            if (l.rfind(key + "=", 0) == 0) { l = key + "=" + val; found = true; }
            lines.push_back(l);
        }
        fclose(f);
    }
    if (!found) lines.push_back(key + "=" + val);
    // #sum 必须重算：App 用 crc32(前面所有字节) 校验，留着旧值会让 daemon
    // 把整份配置当成"写了一半"丢掉（storage/paused 全回默认值）。
    std::string body;
    for (auto& l : lines) {
        if (l.rfind("#sum=", 0) == 0) continue;
        body += l + "\n";
    }
    char sumLine[32];
    snprintf(sumLine, sizeof(sumLine), "#sum=%08x\n", crc32of((const uint8_t*)body.data(), body.size()));
    body += sumLine;

    std::string tmp = path + ".dctmp";
    FILE* o = fopen(tmp.c_str(), "w");
    if (o == nullptr) {
        ALOGE("dashcamd: setAppSetting fopen(%s) failed: %s", tmp.c_str(), strerror(errno));
        return false;
    }
    fwrite(body.data(), 1, body.size(), o);
    fclose(o);
    chmod(tmp.c_str(), 0666);
    if (rename(tmp.c_str(), path.c_str()) != 0) {
        ALOGE("dashcamd: setAppSetting rename failed: %s", strerror(errno));
        return false;
    }
    g_lastConfCheck = 0;   // 立刻重读
    return true;
}


static long long fileSizeOf(const char* path);   // 定义在后面（buildStatusText 附近）

// ================= 飞书机器人（root 侧托管，App 不需要 adb） =================
// App 把二进制/脚本/配置写进自己的 files/bot/，这里负责装到 /data/local/tmp 并起停。
static const char* kBotDir = "/data/local/tmp/feishu-bot";
static const char* kBotAppDir = "/data/media/0/Android/data/com.dashcam.viewer/files/bot";

static std::string readLastLine(const std::string& path, size_t maxLen) {
    FILE* f = fopen(path.c_str(), "r");
    if (f == nullptr) return "";
    std::string last, line;
    char buf[512];
    while (fgets(buf, sizeof(buf), f) != nullptr) {
        line = buf;
        while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.pop_back();
        if (!line.empty()) last = line;
    }
    fclose(f);
    if (last.size() > maxLen) last = last.substr(last.size() - maxLen);
    return last;
}

static bool copyFileTo(const std::string& from, const std::string& to, mode_t mode) {
    FILE* in = fopen(from.c_str(), "rb");
    if (in == nullptr) return false;
    FILE* out = fopen(to.c_str(), "wb");
    if (out == nullptr) { fclose(in); return false; }
    char buf[65536];
    size_t n;
    bool ok = true;
    while ((n = fread(buf, 1, sizeof(buf), in)) > 0) {
        if (fwrite(buf, 1, n, out) != n) { ok = false; break; }
    }
    fclose(in);
    if (fclose(out) != 0) ok = false;
    if (ok) chmod(to.c_str(), mode);
    return ok;
}

static bool botProcessAlive() { return findProcess("feishu-bot") > 0; }

static bool botSupervisorAlive() {
    std::string ps = runCmd("ps -A -o ARGS 2>/dev/null | grep '[r]un\\.sh' | head -1");
    return !ps.empty();
}


static std::string readWholeFile(const std::string& path, size_t maxBytes) {
    FILE* f = fopen(path.c_str(), "r");
    if (f == nullptr) return "";
    std::string out;
    char buf[1024];
    while (fgets(buf, sizeof(buf), f) != nullptr) {
        out += buf;
        if (out.size() > maxBytes) {
            out = out.substr(out.size() - maxBytes);   // 太大就留尾部（日志场景更关心最近）
            break;
        }
    }
    fclose(f);
    return out;
}

// bot.log 的末尾 N 行（App 的"查看日志"用）
static std::string readTailLines(const std::string& path, int lines, size_t maxBytes) {
    std::string all = readWholeFile(path, 256 * 1024);
    if (all.empty()) return "";
    std::vector<size_t> starts;
    starts.push_back(0);
    for (size_t i = 0; i < all.size(); i++) {
        if (all[i] == '\n' && i + 1 < all.size()) starts.push_back(i + 1);
    }
    size_t from = starts.size() > (size_t)lines ? starts[starts.size() - lines] : 0;
    std::string out = all.substr(from);
    if (out.size() > maxBytes) out = out.substr(out.size() - maxBytes);
    return out;
}


// ================= 组件安装（一键启用，daemon 版：不需要 adb） =================
// App 把 dashcamd / libevsproxy_preload.so / dashcamd.rc / tether.dex 解包到
// /data/media/0/Android/data/com.dashcam.viewer/files/pkg/，这里负责装到 /vendor。
// 注意：替换正在运行的自己的二进制必须用"临时文件 + rename"，直接写会 ETXTBSY。
static bool copyOverRunning(const std::string& src, const std::string& dst, mode_t mode) {
    std::string tmp = dst + ".new";
    if (!copyFileTo(src, tmp, mode)) {
        unlink(tmp.c_str());
        return false;
    }
    if (rename(tmp.c_str(), dst.c_str()) != 0) {
        ALOGE("dashcamd: rename %s -> %s: %s", tmp.c_str(), dst.c_str(), strerror(errno));
        unlink(tmp.c_str());
        return false;
    }
    return true;
}

// 给厂商 EVS 服务的 rc 加三行（LD_PRELOAD / media_rw / DAC_OVERRIDE），幂等
static std::string patchEvsRc(const std::string& rc) {
    bool hasPreload = rc.find("libevsproxy_preload") != std::string::npos;
    bool hasMediaRw = rc.find("media_rw") != std::string::npos;
    bool hasDac = rc.find("DAC_OVERRIDE") != std::string::npos;
    std::string out;
    size_t pos = 0;
    while (true) {
        size_t nl = rc.find('\n', pos);
        std::string line = rc.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
        std::string trimmed = line;
        while (!trimmed.empty() && (trimmed.front() == ' ' || trimmed.front() == '\t')) trimmed.erase(0, 1);
        std::string indent = line.substr(0, line.size() - trimmed.size());
        if (!hasMediaRw && trimmed == "group root") line = indent + "group root sdcard_rw media_rw";
        out += line;
        out += '\n';
        if (!hasPreload && trimmed == "class hal") {
            out += "\t setenv LD_PRELOAD /vendor/lib64/libevsproxy_preload.so\n";
        }
        if (!hasDac && trimmed == "user root") {
            out += indent + "capabilities BLOCK_SUSPEND SYS_NICE DAC_OVERRIDE\n";
        }
        if (nl == std::string::npos) break;
        pos = nl + 1;
    }
    return out;
}


// 去掉我们给厂商 EVS rc 加的三行（一键启用时加的）
static std::string restoreEvsRc(const std::string& rc) {
    std::string out;
    size_t pos = 0;
    while (true) {
        size_t nl = rc.find('\n', pos);
        std::string line = rc.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
        std::string trimmed = line;
        while (!trimmed.empty() && (trimmed.front() == ' ' || trimmed.front() == '\t')) trimmed.erase(0, 1);
        bool drop = trimmed.rfind("setenv LD_PRELOAD", 0) == 0
                || trimmed == "capabilities BLOCK_SUSPEND SYS_NICE DAC_OVERRIDE";
        if (!drop) {
            std::string indent = line.substr(0, line.size() - trimmed.size());
            if (trimmed == "group root sdcard_rw media_rw") line = indent + "group root";
            out += line;
            out += '\n';
        }
        if (nl == std::string::npos) break;
        pos = nl + 1;
    }
    return out;
}

// 把我们装过的东西**全部**清干净：删文件、还原厂商 EVS 的 rc、恢复被改名的原厂 rc。
// 一键启用前先跑一遍（保证每次都从"原厂状态"开始），"恢复原厂"也走这里。
static std::string purgeOurComponents() {
    // 先停飞书机器人：它是 daemon 用 setsid 拉起的子进程，会继承 dashcamd 的锁 fd。
    // 不先杀它，恢复原厂/重装后新的 dashcamd 会报 "another instance is running" 直接退出。
    runCmd("pkill -9 -f /data/local/tmp/feishu-bot 2>/dev/null");
    runCmd("pkill -9 -f feishu-bot/run.sh 2>/dev/null");
    usleep(300 * 1000);
    runCmd("mount -o remount,rw /vendor 2>&1");
    std::string mnt = runCmd("mount | grep ' /vendor ' | head -1");
    if (mnt.find("rw") == std::string::npos) {
        ALOGW("dashcamd: purge -> /vendor still ro: %s", mnt.c_str());
        return "ERR purge vendor-ro";
    }
    const std::string evsRc = "/vendor/etc/init/android.hardware.automotive.evs@1.0-service.rc";
    const std::string evsDisabled = "/vendor/etc/init/evs.disabled.rc";
    // 测试脚本曾把原厂 rc 改名成 evs.disabled.rc，这里换回来
    if (access(evsRc.c_str(), F_OK) != 0 && access(evsDisabled.c_str(), F_OK) == 0) {
        rename(evsDisabled.c_str(), evsRc.c_str());
        ALOGI("dashcamd: purge -> restored evs.disabled.rc");
    }
    // 最忠实的还原：APK 里带的原厂 rc（从第一次改动前备份下来的原文，逐字节一致）
    bool restoredPristine = false;
    const std::string kPristine = "/data/media/0/Android/data/com.dashcam.viewer/files/pkg/evs-service.rc.orig";
    if (access(kPristine.c_str(), F_OK) == 0) {
        std::string orig = readWholeFile(kPristine, 65536);
        if (orig.find("class hal") != std::string::npos) {
            std::string tmp = "/vendor/etc/init/.evs-service.rc.new";
            FILE* f = fopen(tmp.c_str(), "wb");
            if (f != nullptr) {
                fwrite(orig.data(), 1, orig.size(), f);
                fclose(f);
                chmod(tmp.c_str(), 0644);
                if (rename(tmp.c_str(), evsRc.c_str()) == 0) {
                    restoredPristine = true;
                    ALOGI("dashcamd: purge -> evs rc restored from APK pristine copy");
                }
            }
        }
    }
    // 早期版本在 /data/local/tmp 留过原厂 rc 备份：有就用它
    const char* kRcBackup = "/data/local/tmp/evs-rc-backup.rc";
    if (access(kRcBackup, F_OK) == 0) {
        std::string bak = readWholeFile(kRcBackup, 65536);
        bool isOurs = bak.find("vendor.evs-hal-mock") != std::string::npos
                || bak.find("vendor.dashcam-engine") != std::string::npos
                || bak.find("libevsproxy_preload") != std::string::npos;
        if (bak.find("class hal") != std::string::npos && !isOurs) {
            std::string tmp = "/vendor/etc/init/.evs-service.rc.new";
            FILE* f = fopen(tmp.c_str(), "wb");
            if (f != nullptr) {
                fwrite(bak.data(), 1, bak.size(), f);
                fclose(f);
                chmod(tmp.c_str(), 0644);
                if (rename(tmp.c_str(), evsRc.c_str()) == 0) {
                    ALOGI("dashcamd: purge -> evs rc restored from backup");
                    unlink(kRcBackup);
                }
            }
        }
    }
    std::string rcText = restoredPristine ? std::string() : readWholeFile(evsRc, 65536);
    if (!rcText.empty()) {
        std::string restored = restoreEvsRc(rcText);
        if (restored != rcText) {
            std::string tmp = "/vendor/etc/init/.evs-service.rc.new";
            FILE* f = fopen(tmp.c_str(), "wb");
            if (f != nullptr) {
                fwrite(restored.data(), 1, restored.size(), f);
                fclose(f);
                chmod(tmp.c_str(), 0644);
                rename(tmp.c_str(), evsRc.c_str());
            }
        }
    }
    // 我们自己的组件（录制进程、引擎、代理库、init 服务定义）
    runCmd("rm -f /vendor/bin/dashcamd /vendor/bin/evs_proxy_standalone "
           "/vendor/lib64/libevsproxy_preload.so /vendor/lib64/libevsrename.so "
           "/vendor/etc/init/dashcamd.rc /vendor/etc/init/evs-engine.rc "
           "/vendor/etc/init/evs-vendor-fallback.rc "
           "/vendor/etc/init/vendor.evs-hal-mock.rc 2>&1");   // 老版本的 fallback rc 名字
    runCmd("rm -rf /vendor/dashcam 2>&1");                     // 早期版本用它放组件备份
    // 运行期残留
    runCmd("rm -f /data/local/tmp/dashcam_tether.dex /data/local/tmp/dashcam.token "
           "/data/local/tmp/evs_soft_restart /data/local/tmp/dashcam_qr.png "
           "/data/local/tmp/dashcamd.new /data/local/tmp/engine.new "
           "/data/local/tmp/evs-rc-backup.rc 2>&1");
    runCmd("rm -f /data/local/tmp/dashcamd.* 2>&1");   // 早期留下的 dashcamd 备份 + 单实例锁
    runCmd("rm -f /data/local/tmp/evs_proxy /data/local/tmp/evs_probe "
           "/data/local/tmp/libevsrename.so /data/local/tmp/evs_vendor.log "
           "/data/local/tmp/evs_rc_before.txt /data/local/tmp/dc_log.txt* 2>&1");
    runCmd("rm -rf /data/local/tmp/feishu-bot /data/local/tmp/dashcam_thumbs "
           "/data/local/tmp/dashcam_cache /data/vendor/dashcam "
           "/data/local/tmp/dashcam-backup-* /data/local/tmp/dashcam_frames 2>&1");
    runCmd("rm -f /data/local/tmp/evs_proxy_standalone /data/local/tmp/evsproxy.new "
           "/data/local/tmp/dashcamd.new /data/local/tmp/engine.new 2>&1");
    runCmd("restorecon -R /vendor/etc/init 2>&1");
    ALOGI("dashcamd: purge done (our components removed, evs rc restored)");
    return "OK purge";
}

// 恢复原厂：清理 + 停我们的服务 + 把相机交回厂商 HAL，然后自己退出（init 不会再拉起）
static std::string ctlUninstallComponents() {
    std::string pr = purgeOurComponents();
    if (pr.rfind("ERR", 0) == 0) return pr;
    ctl().stopEngine();
    ctl().stop(initsvc::kFallbackService);
    usleep(800000);
    // 原厂服务名（rc 刚写回去，init 只在开机解析 rc，所以这里通常 start 不了）：
    // 明确记录状态，别假装成功 —— 360 要等下次重启才恢复由原厂 HAL 提供。
    ctl().start("android.hardware.automotive.evs@1.0-service");
    std::string evsState = runCmd("getprop init.svc.android.hardware.automotive.evs@1.0-service");
    while (!evsState.empty() && (evsState.back() == '\n' || evsState.back() == ' ')) evsState.pop_back();
    if (evsState.empty()) {
        ALOGW("dashcamd: purge -> 原厂 EVS 服务还没被 init 加载，360 需重启车机后恢复");
    } else {
        ALOGI("dashcamd: purge -> 原厂 EVS 服务 state=%s", evsState.c_str());
    }
    bool gone = access("/vendor/bin/dashcamd", F_OK) != 0
            && access("/vendor/lib64/libevsproxy_preload.so", F_OK) != 0;
    ALOGI("dashcamd: ctl uninstall -> gone=%d", gone ? 1 : 0);
    if (!gone) return "ERR uninstall leftover";
    // 让出半秒把响应发出去，再停掉自己（init 的 dashcamd 服务也会被标记 stopped）
    std::thread([] {
        usleep(800000);
        g_running.store(false);
        ctl().stop("dashcamd");
        usleep(200000);
        _exit(0);
    }).detach();
    return "OK uninstall reboot=1";
}

static std::string ctlInstallComponents() {
    // 装之前先把可能的残留清掉（旧锁被 bot 子进程继承时会让新 daemon 直接退出）
    runCmd("pkill -9 -f /data/local/tmp/feishu-bot 2>/dev/null");
    runCmd("rm -f /data/local/tmp/dashcamd.lock 2>/dev/null");
    // 先完全恢复原厂状态：把老版本/新版本改过的东西全部清掉，再从头装
    std::string pr = purgeOurComponents();
    if (pr.rfind("ERR", 0) == 0) return pr;
    const std::string appDir = "/data/media/0/Android/data/com.dashcam.viewer/files/pkg";
    auto exists = [](const std::string& p) {
        struct stat s = {};
        return stat(p.c_str(), &s) == 0 && s.st_size > 0;
    };
    std::string srcBin = appDir + "/dashcamd";
    std::string srcRc = appDir + "/dashcamd.rc";
    // 独立引擎后不再需要 preload（旧版靠 LD_PRELOAD 注入厂商 HAL）
    if (!exists(srcBin)) return "ERR install no-payload";

    runCmd("mount -o remount,rw /vendor 2>&1");
    std::string mnt = runCmd("mount | grep ' /vendor ' | head -1");
    if (mnt.find("rw") == std::string::npos) {
        ALOGW("dashcamd: ctl install -> /vendor still ro: %s", mnt.c_str());
        return "ERR install vendor-ro";
    }

    ctl().stop(initsvc::kFallbackService);
    usleep(600000);

    unlink("/vendor/lib64/libevsproxy_preload.so");
    unlink("/vendor/etc/init/vendor.evs-hal-mock.rc");
    if (!copyOverRunning(srcBin, "/vendor/bin/dashcamd", 0755))
        return "ERR install copy-bin";

    const std::string evsRc = "/vendor/etc/init/android.hardware.automotive.evs@1.0-service.rc";
    // 把原厂 rc 存一份（只在本文件"不是我们的"时才备份，避免把我们的服务当原厂）
    {
        std::string cur = readWholeFile(evsRc, 65536);
        bool ours = cur.find("vendor.dashcam-engine") != std::string::npos
                || cur.find("vendor.evs-hal-mock") != std::string::npos;
        if (!cur.empty() && !ours && access("/data/local/tmp/evs-rc-backup.rc", F_OK) != 0) {
            FILE* f = fopen("/data/local/tmp/evs-rc-backup.rc", "wb");
            if (f != nullptr) {
                fwrite(cur.data(), 1, cur.size(), f);
                fclose(f);
            }
        }
    }
    // 用**引擎服务**替换厂商 EVS 的 rc（这是现网验证过的布局：
    // 只声明 vendor.dashcam-engine，厂商 HAL 不再声明，避免两个 EVS 服务抢相机）
    if (exists(appDir + "/evs-engine.rc")) {
        if (!copyOverRunning(appDir + "/evs-engine.rc", evsRc, 0644))
            return "ERR install evs-rc";
        ALOGI("dashcamd: ctl install -> engine rc installed");
    }
    unlink("/vendor/etc/init/evs-engine.rc");
    unlink("/vendor/etc/init/evs-vendor-fallback.rc");
    if (exists(srcRc)) copyOverRunning(srcRc, "/vendor/etc/init/dashcamd.rc", 0644);
    // 相机引擎也一起更新（以前没打包进 APK，车友的引擎一直是旧版，
    // 旧版在开机时容易"一帧不出"导致 360 黑屏，只能靠重启碰运气）
    std::string srcEngine = appDir + "/evs_proxy_standalone";
    bool engineNew = false;
    if (exists(srcEngine)) {
        engineNew = copyOverRunning(srcEngine, "/vendor/bin/evs_proxy_standalone", 0755);
        ALOGI("dashcamd: ctl install engine -> %d", engineNew ? 1 : 0);
    }
    if (exists(appDir + "/tether.dex"))
        copyFileTo(appDir + "/tether.dex", "/data/local/tmp/dashcam_tether.dex", 0644);

    runCmd("chown root:root /vendor/bin/dashcamd /vendor/etc/init/dashcamd.rc 2>&1");
    runCmd("restorecon -R /vendor/etc/init /vendor/bin/dashcamd 2>&1");

    long long b1 = fileSizeOf("/vendor/bin/dashcamd");
    long long b3 = fileSizeOf("/vendor/bin/evs_proxy_standalone");
    bool preloadOk = readWholeFile(evsRc, 65536).find("vendor.dashcam-engine") != std::string::npos;
    if (b1 <= 0 || !preloadOk) {
        ALOGE("dashcamd: ctl install self-check failed bin=%lld engineRc=%d",
              b1, preloadOk ? 1 : 0);
        return "ERR install self-check";
    }
    if (engineNew) {
        // 引擎换了二进制要重启才生效。init 里有服务定义就让它重启；
        // 没有（首次安装、rc 还没被 init 读到）就直接拉起独立进程 —— 不用重启车机。
        std::string svc = runCmd("getprop init.svc.vendor.dashcam-engine");
        if (!svc.empty()) {
            ctl().restartEngine();
            ALOGI("dashcamd: ctl install -> engine restarted via init (svc=%s)", svc.c_str());
        } else {
            ctl().stop(initsvc::kFallbackService);
            usleep(300000);
            runCmd("setsid /vendor/bin/evs_proxy_standalone --backend=v4l2 "
                   ">/dev/null 2>&1 </dev/null &");
            ALOGI("dashcamd: ctl install -> engine started directly (no init svc yet)");
        }
        usleep(1500000);
    }

    // 录制进程自己也要换成新二进制：init 有定义就让它重启，没有就退出前拉一个新的。
    // 放在响应之后做，避免把这次 HTTP 响应掐断。
    {
        std::string dsvc = runCmd("getprop init.svc.dashcamd");
        if (!dsvc.empty()) {
            std::thread([] {
                usleep(1500 * 1000);
                g_running.store(false);
                ctl().restart("dashcamd");
                usleep(300 * 1000);
                _exit(0);
            }).detach();
        } else {
            std::thread([] {
                usleep(1500 * 1000);
                g_running.store(false);
                runCmd("(sleep 1; setsid /vendor/bin/dashcamd >/dev/null 2>&1 </dev/null &) &");
                usleep(300 * 1000);
                _exit(0);
            }).detach();
        }
        ALOGI("dashcamd: ctl install -> recorder will restart shortly (svc=%s)", dsvc.c_str());
    }
    std::string out = "OK install bin=" + std::to_string(b1)
            + " engine=" + std::to_string(b3) + " reboot=1";
    ALOGI("dashcamd: ctl install -> %s", out.c_str());
    return out;
}

static std::string botStatusText() {
    std::string bin = std::string(kBotDir) + "/feishu-bot";
    std::string json = std::string(kBotDir) + "/bot.json";
    std::string log = std::string(kBotDir) + "/bot.log";
    long long binSize = fileSizeOf(bin.c_str());
    bool conf = fileSizeOf(json.c_str()) > 0;
    std::string link = runCmd(("grep -c '\u98de\u4e66\u957f\u8fde\u63a5\u5c31\u7eea' " + log
                              + " 2>/dev/null").c_str());
    bool linked = !link.empty() && link[0] != '0';
    std::string tail = readLastLine(log, 160);
    std::string out;
    out += "bin=" + std::to_string(binSize > 0 ? 1 : 0) + "\n";
    out += "binsize=" + std::to_string(binSize) + "\n";
    out += "conf=" + std::to_string(conf ? 1 : 0) + "\n";
    out += "run=" + std::to_string(botProcessAlive() ? 1 : 0) + "\n";
    out += "sup=" + std::to_string(botSupervisorAlive() ? 1 : 0) + "\n";
    out += "link=" + std::to_string(linked ? 1 : 0) + "\n";
    out += "tail=" + tail + "\n";
    return out;
}

// /ctl 动作：热点（ADB 开关已移除 —— 这台车的 ADB 模式是车身侧 USB mux，
// Android 的 persist.sys.usb.config 动不了它，见 docs/test-2026-11-13.md #155）
static std::string handleCtl(const std::string& cmd) {
    if (cmd == "pause" || cmd == "resume") {
        wakeEncodeLoop();   // 空闲时编码线程可能正等着超时，立刻叫醒（恢复录制仍是毫秒级）
        bool pause = (cmd == "pause");
        if (!pause) {
            // 下电会把相机释放掉；用户点"继续录制"时必须把它要回来，
            // 否则 paused=0 了但相机还是空，界面一直红、只能重启车机
            bool wasWanted = g_camWanted.load();
            g_screenOff.store(false);
            g_camWanted.store(true);
            if (!wasWanted) {
                std::string svc = runCmd("getprop init.svc.vendor.dashcam-engine");
                if (svc.find("running") == std::string::npos) {
                    ALOGW("dashcamd: ctl resume -> engine not running, starting it");
                    ctl().startEngine();
                }
                ALOGW("dashcamd: ctl resume -> re-arm camera");
            }
        }
        // 手动模式：录制的开关是 App 目录下的 rec_on 标记文件（daemon 每轮检查），
        // 改 paused 配置没用 —— 两种模式由这里统一处理，App 只管调 pause/resume。
        if (g_recMode.load() == 1) {
            if (pause) {
                unlink(g_recOnPath.c_str());
            } else {
                FILE* f = fopen(g_recOnPath.c_str(), "w");
                if (f != nullptr) { fclose(f); chmod(g_recOnPath.c_str(), 0666); }
            }
            // 等编码线程真正切过去（通常几十~几百毫秒），最多 1.5 秒
            for (int i = 0; i < 75 && g_effPaused.load() != pause; i++) usleep(20 * 1000);
            ALOGI("dashcamd: ctl %s -> manual mode, rec_on=%d", cmd.c_str(),
                  access(g_recOnPath.c_str(), F_OK) == 0 ? 1 : 0);
            return std::string("OK ") + cmd;
        }
        g_pauseOverride.store(pause ? 1 : 0);
        g_paused.store(pause);
        setAppSetting("paused", pause ? "1" : "0");   // 持久化（App 会看到）
        g_lastConfCheck = 0;
        // 以前固定 sleep(1)：App 点一下要等 1 秒才有反应，就是"卡卡的"主因之一。
        // 现在等"真的切过去"就返回，通常几十~几百毫秒。
        for (int i = 0; i < 75 && g_effPaused.load() != pause; i++) usleep(20 * 1000);
        ALOGI("dashcamd: ctl %s -> paused=%d (override=%d)", cmd.c_str(),
              (int)g_paused.load(), (int)g_pauseOverride.load());
        return std::string("OK ") + cmd;
    }
    // 拖动改视角：/ctl?cmd=blind_view_set&side=l|r&yaw=-34&pitch=8[&roll=40]
    // 只改运行时参数并让该路 LUT 失效，下次 /blindlut 会按新参数重建
    if (cmd.rfind("blind_view_set", 0) == 0) {
        std::string side = "l";
        int yaw = 999, pitch = 999, roll = 999;
        // 参数用逗号塞进 cmd（handleCtl 只拿得到 cmd）：blind_view_set,side=l,yaw=-40,pitch=8
        size_t p1 = cmd.find("side=");
        if (p1 != std::string::npos) side = cmd.substr(p1 + 5, 1);
        size_t p2 = cmd.find("yaw=");
        if (p2 != std::string::npos) yaw = atoi(cmd.c_str() + p2 + 4);
        size_t p3 = cmd.find("pitch=");
        if (p3 != std::string::npos) pitch = atoi(cmd.c_str() + p3 + 6);
        size_t p4 = cmd.find("roll=");
        if (p4 != std::string::npos) roll = atoi(cmd.c_str() + p4 + 5);
        const int camIdx = (side == "l") ? 2 : 1;
        if (camIdx == 2) {
            if (yaw != 999 && yaw >= -60 && yaw <= 60) g_blindYawL.store(yaw);
            if (pitch != 999 && pitch >= -60 && pitch <= 60) g_blindPitchL.store(pitch);
            if (roll != 999 && roll >= -40 && roll <= 40) g_blindRollL.store(roll);
        } else {
            if (yaw != 999 && yaw >= -60 && yaw <= 60) g_blindYawR.store(yaw);
            if (pitch != 999 && pitch >= -60 && pitch <= 60) g_blindPitchR.store(pitch);
            if (roll != 999 && roll >= -40 && roll <= 40) g_blindRollR.store(roll);
        }
        g_blindLutDirty.store(1);   // 让缓存失效，下次按新参数重建
        ALOGI("dashcamd: blind view set %s yaw=%d pitch=%d roll=%d (cam=%d)",
              side.c_str(), yaw, pitch, roll, camIdx);
        return "OK blind_view_set";
    }
    if (cmd.rfind("blind_side=", 0) == 0) {
        int v = atoi(cmd.c_str() + 11);
        if (v < 0) v = -1;
        if (v > 3) v = 3;
        g_blindSimSide.store(v);
        g_blindSimSetNs.store(monoNs());
        ALOGI("dashcamd: blind sim side -> %d", v);
        return std::string("OK blind_side=") + std::to_string(v);
    }
    if (cmd == "dual_on" || cmd == "dual_off") {
        // App 检测到 360（com.geely.avm）在前台时打开，关闭时关掉
        int on = (cmd == "dual_on") ? 1 : 0;
        g_forceDual.store(on);
        ALOGI("dashcamd: force dual -> %d", on);
        return std::string("OK dual=") + (on ? "1" : "0");
    }
    if (cmd == "logurl") {
        char buf[256];
        snprintf(buf, sizeof(buf), "http://%s:%d/log?k=%s", lanIp().c_str(), g_httpPort.load(),
                 g_token.c_str());
        return std::string("OK ") + buf;
    }
    if (cmd == "boturl") {
        char buf[256];
        snprintf(buf, sizeof(buf), "http://%s:%d/botcfg?k=%s", lanIp().c_str(), g_httpPort.load(),
                 g_token.c_str());
        return std::string("OK ") + buf;
    }
    if (cmd == "overlay_grant") {
        // adbd 有时候起不来，App 的悬浮窗授权改走这里（daemon 本身是 root）。
        // 注意：必须用绝对路径 —— init 拉起的进程 PATH 里不一定有 /system/bin。
        // /system/bin/appops 只是个 shell 包装（内部调 cmd），init 环境下 PATH 里没有 cmd，
        // 所以直接调 /system/bin/cmd。
        std::string out = execRoot("/system/bin/cmd appops set com.dashcam.viewer "
                                   "SYSTEM_ALERT_WINDOW allow");
        std::string chk = execRoot("/system/bin/cmd appops get com.dashcam.viewer "
                                   "SYSTEM_ALERT_WINDOW");
        ALOGI("dashcamd: ctl overlay_grant -> %s | %s", out.c_str(), chk.c_str());
        if (chk.find("allow") != std::string::npos) return "OK overlay_grant";
        return "ERR overlay_grant " + chk;
    }
    if (cmd == "bot_status") {
        return botStatusText();
    }
    if (cmd == "bot_install") {
        runCmd("mkdir -p /data/local/tmp/feishu-bot");
        std::string src = std::string(kBotAppDir) + "/feishu-bot";
        std::string dst = std::string(kBotDir) + "/feishu-bot";
        struct stat st = {};
        if (stat(src.c_str(), &st) != 0 || st.st_size <= 0) return "ERR bot_install no-payload";
        if (!copyFileTo(src, dst, 0755)) return "ERR bot_install copy";
        std::string rsrc = std::string(kBotAppDir) + "/run.sh";
        std::string rdst = std::string(kBotDir) + "/run.sh";
        if (stat(rsrc.c_str(), &st) == 0 && st.st_size > 0) copyFileTo(rsrc, rdst, 0755);
        long long sz = fileSizeOf(dst.c_str());
        ALOGI("dashcamd: ctl bot_install -> %lld bytes", sz);
        return sz > 0 ? ("OK bot_install " + std::to_string(sz)) : "ERR bot_install size";
    }
    if (cmd == "bot_config") {
        runCmd("mkdir -p /data/local/tmp/feishu-bot");
        std::string src = std::string(kBotAppDir) + "/bot.json";
        std::string dst = std::string(kBotDir) + "/bot.json";
        struct stat st = {};
        if (stat(src.c_str(), &st) != 0 || st.st_size <= 0) return "ERR bot_config no-payload";
        if (!copyFileTo(src, dst, 0600)) return "ERR bot_config copy";
        ALOGI("dashcamd: ctl bot_config -> %lld bytes", (long long)st.st_size);
        return "OK bot_config";
    }
    if (cmd == "install") {
        return ctlInstallComponents();
    }
    if (cmd == "uninstall") {
        return ctlUninstallComponents();
    }
#ifdef DASHCAM_ENABLE_ENCPROBE
    if (cmd == "encprobe") {
        // 诊断口：验证厂商编码器是否支持 MediaCodec 输入 Surface（GPU 转换）。默认**不编进发布版**
        // （recorder/build.sh 不定义 DASHCAM_ENABLE_ENCPROBE）；现场排查时加
        // -DDASHCAM_ENABLE_ENCPROBE 再编。它会现场 configure 3 次 AVC 编码器，与 4 路
        // 录制抢同一个 VPU，所以不能默认开着随包发。
        // 它是**唯一的编码器诊断实现**：离线工具 tools/surfacetest 走同一份 videoenc.h，
        // 以前两边各写一套参数（评审待办 3）。
        static constexpr int kProbeCreateFailed = -999;
        auto tryCfg = [](int colorFmt, bool makeSurface, std::string& detail) -> int {
            AMediaCodec* c = AMediaCodec_createEncoderByType("video/avc");
            if (c == nullptr) { detail = "create=null"; return kProbeCreateFailed; }
            AMediaFormat* f = videoenc::format(CH_W, CH_H, g_bitrate, 25, 1, colorFmt, false);
            media_status_t st = AMEDIA_ERROR_UNKNOWN;
            if (f != nullptr) {
                st = AMediaCodec_configure(c, f, nullptr, nullptr,
                                           AMEDIACODEC_CONFIGURE_FLAG_ENCODE);
                AMediaFormat_delete(f);
            }
            detail = "cfg=" + std::to_string((int)st);
            if (st == AMEDIA_OK && makeSurface) {
                ANativeWindow* w = nullptr;
                media_status_t s2 = AMediaCodec_createInputSurface(c, &w);
                detail += " surface=" + std::to_string((int)s2);
                if (s2 == AMEDIA_OK && w != nullptr) {
                    media_status_t s3 = AMediaCodec_start(c);
                    detail += " start=" + std::to_string((int)s3);
                    if (s3 == AMEDIA_OK) {
                        ssize_t idx = AMediaCodec_dequeueInputBuffer(c, 100000);
                        detail += " dq=" + std::to_string((long)idx);
                        AMediaCodec_stop(c);
                    }
                    // createInputSurface 的窗口引用归调用方，不 release 就是每次探测漏一个
                    ANativeWindow_release(w);
                }
            }
            AMediaCodec_delete(c);
            return (int)st;
        };
        std::string d1, d2, d3;
        tryCfg(videoenc::kFmtNv12, false, d1);
        tryCfg(videoenc::kFmtSurface, true, d2);
        tryCfg(videoenc::kFmtUnset, true, d3);
        std::string r = "OK nv12[" + d1 + "] surface_fmt[" + d2 + "] auto[" + d3 + "]";
        ALOGI("dashcamd: ctl encprobe -> %s", r.c_str());
        return r;
    }
#endif  // DASHCAM_ENABLE_ENCPROBE
    if (cmd == "recover") {
        // "无法启用录制/状态栏红"的自救：重新要相机 + 保证引擎在跑 + 清暂停。
        // 以前遇到这种情况只能重新点"一键启用"（会重装组件并重启一切），太重。
        ALOGW("dashcamd: ctl recover -> re-arm camera, ensure engine");
        g_pauseOverride.store(0);
        g_paused.store(false);
        g_screenOff.store(false);
        g_camWanted.store(true);
        std::string svc = runCmd("getprop init.svc.vendor.dashcam-engine");
        while (!svc.empty() && (svc.back() == '\n' || svc.back() == ' ')) svc.pop_back();
        bool alive = (svc == "running" || svc == "restarting" || svc == "starting");
        if (!alive) {
            ctl().stop(initsvc::kFallbackService);
            usleep(300 * 1000);
            ctl().startEngine();
            ALOGI("dashcamd: ctl recover -> engine was %s, started it", svc.c_str());
        }
        setAppSetting("paused", "0");
        return "OK recover engine=" + std::string(alive ? "running" : "started");
    }
    if (cmd == "evs_start" || cmd == "evs_stop") {
        // ！！我们的引擎（vendor.dashcam-engine）就是相机主服务，必须常驻。
        // 曾经"熄屏联动"在 screen off 时把它 ctl.stop 掉，结果录制停、360 黑屏
        // （2026-11-20 实车踩到）。这里只保证它活着，任何情况下都不停它。
        std::string svc = runCmd("getprop init.svc.vendor.dashcam-engine");
        bool running = svc.find("running") != std::string::npos;
        if (!running) {
            ctl().stop(initsvc::kFallbackService);
            usleep(500000);
            ctl().startEngine();
            ALOGI("dashcamd: ctl %s -> engine was down, restarted it", cmd.c_str());
            return std::string("OK ") + cmd + " engine-restarted";
        }
        ALOGI("dashcamd: ctl %s -> engine running, nothing to do", cmd.c_str());
        return std::string("OK ") + cmd + " engine-running";
    }
    if (cmd == "bot_json") {
        return readWholeFile(std::string(kBotDir) + "/bot.json", 4096);
    }
    if (cmd == "bot_log") {
        return readTailLines(std::string(kBotDir) + "/bot.log", 80, 8192);
    }
    if (cmd == "bot_start") {
        std::string bin = std::string(kBotDir) + "/feishu-bot";
        if (access(bin.c_str(), X_OK) != 0) return "ERR bot_start not-installed";
        if (fileSizeOf((std::string(kBotDir) + "/bot.json").c_str()) <= 0)
            return "ERR bot_start no-config";
        if (botProcessAlive()) return "OK bot_start already";
        if (!botSupervisorAlive()) {
            runCmd("setsid sh /data/local/tmp/feishu-bot/run.sh >/dev/null 2>&1 </dev/null &");
        }
        for (int i = 0; i < 12; i++) {
            usleep(300000);
            if (botProcessAlive()) return "OK bot_start";
        }
        return botSupervisorAlive() ? "OK bot_start supervisor" : "ERR bot_start did-not-start";
    }
    if (cmd == "bot_stop") {
        runCmd("for p in $(ps -A -o PID,ARGS 2>/dev/null | grep -E '[r]un\\.sh|[f]eishu-bot' "
               "| awk '{print $1}'); do kill $p 2>/dev/null; done");
        sleep(1);
        ALOGI("dashcamd: ctl bot_stop -> run=%d sup=%d", botProcessAlive() ? 1 : 0,
              botSupervisorAlive() ? 1 : 0);
        return (botProcessAlive() || botSupervisorAlive()) ? "ERR bot_stop still-running" : "OK bot_stop";
    }
    if (cmd == "bot_remove") {
        runCmd("for p in $(ps -A -o PID,ARGS 2>/dev/null | grep -E '[r]un\\.sh|[f]eishu-bot' "
               "| awk '{print $1}'); do kill $p 2>/dev/null; done");
        sleep(1);
        runCmd("rm -rf /data/local/tmp/feishu-bot");
        return access("/data/local/tmp/feishu-bot", F_OK) == 0 ? "ERR bot_remove" : "OK bot_remove";
    }
    if (cmd == "event") {
        // 手动"标记最近 5 段"不受"启用紧急录像"开关影响：始终有效，
        // 标记后的分段不会被自动删除；空间不足时优先淘汰最早的普通录像。
        std::string prefix = g_curPrefix;
        if (prefix.empty()) return "ERR event not-recording";
        std::string path = g_dir + "/" + prefix + ".event";
        FILE* f = fopen(path.c_str(), "w");
        if (f == nullptr) return "ERR event " + std::string(strerror(errno));
        fclose(f);
        chmod(path.c_str(), 0666);
        ALOGI("dashcamd: ctl event -> %s", path.c_str());
        return "OK event " + prefix;
    }
    // 诊断：把车辆属性的原始批量输出吐出来（排查车速这类字段很有用）
    if (cmd == "carprops") {
        std::string all = carPropsBatch();
        std::string out;
        for (char ch : all) out += (ch == '\n') ? '|' : ch;
        if (out.size() > 1800) out = out.substr(0, 1800);
        return "OK " + out;
    }
    if (cmd == "tether_on" || cmd == "tether_off") {
        const char* arg = (cmd == "tether_on") ? "on" : "off";
        std::string out = execRoot(
                "CLASSPATH=/data/local/tmp/dashcam_tether.dex /system/bin/app_process "
                "/system/bin DashcamTether " + std::string(arg));
        sleep(2);
        bool now = tetherOn();
        ALOGI("dashcamd: ctl %s -> tether=%d (%s)", cmd.c_str(), now ? 1 : 0, out.c_str());
        if ((cmd == "tether_on") == now) return std::string("OK ") + cmd;
        return std::string("ERR ") + cmd + " " + out;
    }
    return "ERR unknown cmd";
}

// 按 /proc/<pid>/cmdline 找进程（pidof 对 >15 字符的名字在部分 toybox 版本上不可靠）
static bool processAliveNamed(const char* needle) {
    DIR* d = opendir("/proc");
    if (d == nullptr) return false;
    bool found = false;
    struct dirent* e;
    while (!found && (e = readdir(d)) != nullptr) {
        if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
        char path[64];
        snprintf(path, sizeof(path), "/proc/%s/cmdline", e->d_name);
        FILE* f = fopen(path, "r");
        if (f == nullptr) continue;
        char buf[512] = {0};
        size_t n = fread(buf, 1, sizeof(buf) - 1, f);
        fclose(f);
        if (n > 0 && strstr(buf, needle) != nullptr) found = true;
    }
    closedir(d);
    return found;
}

// 有移动网络时自动开车机热点（给手机看录像/飞书远程用）
static bool mobileUp() {
    std::string t = runCmd("getprop gsm.network.type 2>/dev/null");
    while (!t.empty() && (t.back() == '\n' || t.back() == ' ')) t.pop_back();
    if (!t.empty() && t != "Unknown") return true;
    std::string rt = runCmd("ip route 2>/dev/null | grep -m1 -E 'rmnet|ccmni|pdp' ");
    return !rt.empty();
}

static void autoTetherLoop() {
    while (g_running.load()) {
        sleep(30);
        if (!g_autoTether.load()) continue;
        if (tetherOn()) continue;
        if (!mobileUp()) continue;
        ALOGI("dashcamd: 检测到移动网络且热点未开 -> 自动开热点");
        execRoot("CLASSPATH=/data/local/tmp/dashcam_tether.dex /system/bin/app_process "
                 "/system/bin DashcamTether on");
        sleep(2);
        ALOGI("dashcamd: auto tether -> %s", tetherOn() ? "on" : "failed");
    }
}

// 引擎自愈：原 engineKeepAliveLoop 已删除。引擎是 init 服务（class hal、非 oneshot），
// 崩溃会被 init 重启；上电边沿/ctl recover 路径会显式 ctl.start，daemon 不再复制监管线程。
// "被 ctl.stop 之后没人 start"这种状态由 powerOffLoop 里的 ensureEngineAlive()
// 兜底（电源开着、引擎不在时 60 秒内拉一次），见那个函数上的注释。

// 停车录制：熄屏 + 车速≈0 视为"停车"。
// g_parkHours==0（默认）= 关闭停车录制 → 一停车就停录 + 释放相机（车机才能睡）；
// >0 = 继续录这么久再停。
static bool parkStopDue() {
    const int64_t since = g_parkSinceMs.load();
    if (since == 0) return false;                       // 没在停车
    const double h = g_parkHours.load();
    if (h <= 0.0) return true;                          // 关闭：停车即停
    const int64_t nowMs = (int64_t)time(nullptr) * 1000;
    return nowMs - since > (int64_t)(h * 3600.0 * 1000.0);
}

static void screenStateTick() {
    static std::string path = "/data/media/0/Android/data/com.dashcam.viewer/files/screen_state";

        int v = -1;
        // 优先用真实屏幕状态：App 被杀后文件会永远停在 0（熄屏锁车 3 分钟后回来不录像就是这个）
        int real = sysprobe::screenOn();
        if (real >= 0) {
            v = real;
        } else {
            struct stat st{};
            bool fresh = stat(path.c_str(), &st) == 0 &&
                         (monoNs() / 1000000000LL - st.st_mtime) < 180;   // 文件只在 3 分钟内有效
            if (fresh) {
                FILE* f = fopen(path.c_str(), "r");
                if (f != nullptr) {
                    if (fscanf(f, "%d", &v) != 1) v = -1;
                    fclose(f);
                }
            }
        }
        if (v >= 0) {
            bool off = (v == 0);
            if (off != g_screenOff.load()) {
                g_screenOff.store(off);
                // 熄屏**不再**释放相机、也不再停录（1.2.16 的结论，3.0.5 改回去后
                // 车友锁车黑屏再上车经常"录不了、要重新点一键启用"）。
                // 新引擎自己持有相机并分发给 360/录制，daemon 只是订阅者，让出相机没有意义；
                // 真正断电（VHAL power off）才释放，那由 powerOffLoop 处理。
                ALOGI("dashcamd: screen %s (recording keeps running)", off ? "off" : "on");
            }
        }
        // 停车判定：熄屏 + 车速 <5km/h。上电状态（power==0）由 powerOffLoop 处理，这里不重复。
        {
            const bool parked = g_screenOff.load() && g_speedKmh.load() < 5.0f && g_powerMode.load() != 0;
            static bool wasParked = false;
            if (parked && !wasParked) {
                g_parkSinceMs.store((int64_t)time(nullptr) * 1000);
                ALOGI("dashcamd: 停车开始（park_hours=%.1f，0=停车即停录）", g_parkHours.load());
            } else if (!parked && wasParked) {
                g_parkSinceMs.store(0);
                ALOGI("dashcamd: 停车结束 -> 恢复录制");
                if (!g_camWanted.load()) g_camWanted.store(true);
            }
            wasParked = parked;
            // 到点：释放相机（引擎那边没有订阅者后就不再拉流，车机才能进深睡）
            if (parkStopDue() && g_camWanted.load()) {
                g_camWanted.store(false);
                ALOGI("dashcamd: 停车录制结束（%.1f 小时）-> 停录并释放相机", g_parkHours.load());
            }
        }
    }


static void heartbeatTick() {


        writeStatusHeartbeat();
    }


// 取手机能访问到的 IPv4：
// 车上有多个网卡（eth0/usb0/wlan1），默认路由往往走 usb0/4G，
// 手机连的是热点，所以要优先选 wlan 网卡。
static std::string lanIp() {
    std::string best;
    int bestScore = -1;
    struct ifaddrs* ifs = nullptr;
    if (getifaddrs(&ifs) == 0) {
        for (struct ifaddrs* i = ifs; i != nullptr; i = i->ifa_next) {
            if (i->ifa_addr == nullptr || i->ifa_addr->sa_family != AF_INET) continue;
            if ((i->ifa_flags & IFF_UP) == 0) continue;
            struct sockaddr_in* sin = (struct sockaddr_in*)i->ifa_addr;
            uint32_t a = ntohl(sin->sin_addr.s_addr);
            if (a == 0x7f000001) continue;                       // loopback
            std::string name = i->ifa_name ? i->ifa_name : "";
            int score = 0;
            if (name.rfind("wlan", 0) == 0) score = 100;
            else if (name.rfind("ap", 0) == 0) score = 90;
            else if (name.rfind("eth", 0) == 0) score = 50;
            else score = 10;
            char buf[32] = {0};
            inet_ntop(AF_INET, &sin->sin_addr, buf, sizeof(buf));
            if (score > bestScore) { bestScore = score; best = buf; }
        }
        freeifaddrs(ifs);
    }
    if (bestScore >= 90) return best;   // 只有 wlan/ap 才认为手机能访问
    if (!best.empty()) {
        ALOGW("dashcamd: no wlan interface, best=%s (phone may not reach)", best.c_str());
    }
    return "";
    // 兜底：默认路由地址
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return "";
    struct sockaddr_in dst = {};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(53);
    inet_pton(AF_INET, "223.5.5.5", &dst.sin_addr);
    std::string ip;
    if (connect(fd, (struct sockaddr*)&dst, sizeof(dst)) == 0) {
        struct sockaddr_in me = {};
        socklen_t len = sizeof(me);
        if (getsockname(fd, (struct sockaddr*)&me, &len) == 0) {
            char buf[32] = {0};
            inet_ntop(AF_INET, &me.sin_addr, buf, sizeof(buf));
            ip = buf;
        }
    }
    close(fd);
    return ip;
}

// 状态文本（心跳）：文件写不进去时，App 还能从 HTTP /status 读到
static long long selfBinarySize() {
    struct stat st{};
    if (stat("/proc/self/exe", &st) == 0) return (long long)st.st_size;
    return -1;
}

// 同目录另外两个组件的大小：App 靠这三个数字判断"车上组件是不是比 APK 旧"，
// 不用再去连 adb（adbd 有时候起不来）。
static long long fileSizeOf(const char* path) {
    struct stat st{};
    if (stat(path, &st) == 0) return (long long)st.st_size;
    return -1;
}

// 最近这一小段时间的实际帧率（/status 被轮询时按间隔计算）
static int statusFps() {
    static uint64_t lastFrames = 0;
    static int64_t lastTs = 0;
    int64_t now = monoNs();
    uint64_t f = g_totalFrames.load();
    int fps = 0;
    if (lastTs != 0 && now > lastTs) {
        fps = (int)((f - lastFrames) * 1000000000LL / (now - lastTs));
    }
    lastFrames = f;
    lastTs = now;
    return fps;
}

// 进程自己的 SELinux 域（诊断用：非 su 域时 U 盘/私有目录可能写不了）
static std::string selfDomain() {
    FILE* f = fopen("/proc/self/attr/current", "r");
    if (f == nullptr) return "?";
    char buf[128] = {0};
    if (fgets(buf, sizeof(buf), f) == nullptr) buf[0] = 0;
    fclose(f);
    std::string s = buf;
    while (!s.empty() && (s.back() == '\n' || s.back() == '\0' || s.back() == ' ')) s.pop_back();
    return s.empty() ? "?" : s;
}

// 进程的有效 capability 集（诊断用：init 服务若没给 DAC_OVERRIDE 会体现在这里）
static std::string selfCaps() {
    FILE* f = fopen("/proc/self/status", "r");
    if (f == nullptr) return "?";
    char line[256];
    std::string out = "?";
    while (fgets(line, sizeof(line), f) != nullptr) {
        if (strncmp(line, "CapEff:", 7) != 0) continue;
        const char* q = line + 7;
        while (*q == ' ' || *q == '\t') q++;
        std::string v = q;
        while (!v.empty() && (v.back() == '\n' || v.back() == '\r' || v.back() == ' ')) v.pop_back();
        if (!v.empty()) out = v;
        break;
    }
    fclose(f);
    return out;
}

// 相机状态：ok / no-frame / released
static std::string statusCamState() {
    if (!g_camWanted.load()) return "released";
    int64_t idle = (monoNs() - g_lastFrameNs.load()) / 1000000;
    if (g_lastFrameNs.load() == 0) return "init";
    return idle < 3000 ? "ok" : "no-frame";
}

// ---------------- CPU 采样（排查"偶尔 CPU 高"用） ----------------
// 每 2 秒采一次：本进程 CPU%、系统 busy%、最忙的 3 个线程。
// 车友反馈"偶尔 80%"时，看 /status 这几行就能定位是不是补盲/截图/编码某一路。
static std::atomic<int> g_cpuProc{0};
static std::atomic<int> g_cpuPeak{0};
static std::atomic<int> g_cpuSys{0};
static std::mutex g_cpuMu;
static char g_cpuTop[96] = {0};

static void cpuSampleTick() {
    static const long hz = sysconf(_SC_CLK_TCK) > 0 ? sysconf(_SC_CLK_TCK) : 100;
    static unsigned long long lastU = 0, lastS = 0;
    static unsigned long long lastBusy = 0, lastAll = 0;
    static std::map<int, unsigned long long> lastThread;
    static int64_t lastNs = monoNs();

        int64_t now = monoNs();
        double dt = (double)(now - lastNs) / 1e9;
        lastNs = now;
        if (dt < 0.5) return;
        unsigned long long u = 0, st = 0;
        if (!sysprobe::readProcTicks("/proc/self/stat", u, st, nullptr, 0)) return;
        if (lastU || lastS) {
            int pct = (int)((double)((u + st) - (lastU + lastS)) * 100.0 / (double)hz / dt);
            if (pct < 0) pct = 0;
            g_cpuProc.store(pct);
            if (pct > g_cpuPeak.load()) g_cpuPeak.store(pct);
            // 高 CPU 留痕：现场抓一次日志就能看出是哪个线程（补盲/截图/编码）
            static int64_t lastWarnNs = 0;
            if (pct >= 60 && now - lastWarnNs > 10LL * 1000000000LL) {
                lastWarnNs = now;
                char warnTop[96] = {0};
                { std::lock_guard<std::mutex> lk(g_cpuMu); snprintf(warnTop, sizeof(warnTop), "%s", g_cpuTop); }
                ALOGW("dashcamd: cpu high %d%% (peak %d%%) top=%s",
                      pct, g_cpuPeak.load(), warnTop);
            }
        }
        lastU = u; lastS = st;
        // 系统整体 busy%
        {
            unsigned long long busy = 0, all = 0;
            if (sysprobe::readCpuTotals(busy, all)) {
                if (lastAll && all > lastAll) {
                    g_cpuSys.store((int)((double)(busy - lastBusy) * 100.0 / (double)(all - lastAll)));
                }
                lastAll = all; lastBusy = busy;
            }
        }
        // 线程级：算本窗口内 CPU 增量，取前 3
        std::map<int, unsigned long long> nowThread;
        std::map<int, std::string> names;
        for (const auto& t : sysprobe::readThreadTicks()) {
            nowThread[t.tid] = t.ticks;
            names[t.tid] = t.name;
        }
        std::vector<std::pair<int, std::string>> tops;
        for (auto& kv : nowThread) {
            auto it = lastThread.find(kv.first);
            if (it == lastThread.end() || kv.second <= it->second) return;
            int pct = (int)((double)(kv.second - it->second) * 100.0 / (double)hz / dt);
            if (pct >= 5) tops.push_back({pct, names[kv.first]});
        }
        std::sort(tops.begin(), tops.end(), [](auto& a, auto& b) { return a.first > b.first; });
        char buf[96] = {0};
        int off = 0;
        for (size_t i = 0; i < tops.size() && i < 3 && off < 80; i++) {
            off += snprintf(buf + off, sizeof(buf) - (size_t)off, "%s%s:%d",
                            i ? "," : "", tops[i].second.c_str(), tops[i].first);
        }
        {
            std::lock_guard<std::mutex> lk(g_cpuMu);
            snprintf(g_cpuTop, sizeof(g_cpuTop), "%s", buf);
        }
        lastThread.swap(nowThread);
    }


static std::string cpuTopText() {
    std::lock_guard<std::mutex> lk(g_cpuMu);
    return std::string(g_cpuTop);
}

// enc= 字段：hw=全部硬编；swN=N 路在软编（降级中）；none=没有编码器在跑。
// App 状态栏/飞书用它判断"是不是悄悄降级了" —— 以前只有 top 里看 media.swcodec 才知道。
static std::string encStateText() {
    int live = 0;
    for (int i = 0; i < NCH; i++) if (g_enc[i].codec != nullptr) live++;
    if (live == 0) return "none";
    const int soft = g_encSoftCount.load();
    if (soft == 0) return "hw";
    return "sw" + std::to_string(soft);
}

static std::string buildStatusText() {
    std::string mount = findUsbMount();
    std::string usbName = mount.empty() ? "" : mount.substr(mount.find_last_of('/') + 1);
    unsigned long long usbTotal = 0, usbFree = 0;
    if (!mount.empty()) {
        struct statvfs vfs = {};
        if (statvfs(mount.c_str(), &vfs) == 0) {
            usbTotal = (unsigned long long)vfs.f_blocks * vfs.f_frsize;
            usbFree = (unsigned long long)vfs.f_bavail * vfs.f_frsize;
        }
    }
    int turn = g_turnSide.load();
    char buf[2048];
    snprintf(buf, sizeof(buf),
             "epoch=%ld\nrec=%d\nseg=%s\nstorage=%s\nusbname=%s\nusbmount=%s\n"
             "usbtotal=%llu\nusbfree=%llu\nhttpport=%d\ndir=%s\nturn=%s\ntoken=%s\nip=%s\nusbfail=%s\ndsz=%lld\n"
             "storage_actual=%s\nwritefail=%d\ndiskfree=%lld\ndisktotal=%lld\n"
             "screen=%s\ngear=%d\nspeed=%.1f\nholdoff=%lld\nfps=%d\ncam=%s\ncam_paused=%d\nv360=%d\nselfheal=%d\nrecmode=%d\n"
             "ver=%s\nbuilt=%s %s\n"
             "blindview=%d,%d,%d,%d\nblindroll=%d,%d\n"
             "blindlutkey=v1,%d,%d,%d,%d,%d,%d,%d,%d\nvi=%.0fkm/h,%d,%.1f%%,%.1fL,%.1fC,%.1f/%.1f/%.1f/%.1f raw_speed=%.2f impact=%.2fg/%.2fg\n"
             "uid=%d\nroot=%d\ndomain=%s\nmounts=%s\ncaps=%s\nadbusb=%s\ntether=%s\nusbfs=%s\n"
             "psz=%lld\nrsz=%lld\nauto_tether=%d\nmobile=%d\n"
             "cpu=%d\ncpupk=%d\nsyscpu=%d\ncputop=%s\nenc=%s\n",
             (long)time(NULL), g_effPaused.load() ? 0 : 1, g_curPrefix.c_str(), g_storagePref.c_str(),
             usbName.c_str(), mount.c_str(), usbTotal, usbFree, g_httpPort.load(),
             g_dir.c_str(), turn == 1 ? "left" : (turn == 2 ? "right" : "none"),
             g_token.c_str(), lanIp().c_str(), g_usbFail.c_str(), selfBinarySize(),
             (g_dir == g_internalDir ? "internal" : "usb"),
             g_writeFailSeen.load(), g_diskFree.load(), g_diskTotal.load(),
             g_screenOff.load() ? "off" : "on", g_gearValue.load(), g_speedKmh.load(),
             (long long)std::max<int64_t>(0, (g_wakeHoldoffUntilMs.load() * 1000000LL - monoNs()) / 1000000000LL),
             statusFps(), statusCamState().c_str(), g_camWanted.load() ? 0 : 1,
             g_vendorEvsClients.load(),
             g_selfHealCount.load(), g_recMode.load(),
             DASHCAM_VER, __DATE__, __TIME__,
             g_blindView.load(), g_blindYawL.load(), g_blindYawR.load(), g_blindPitch.load(),
             g_blindRollL.load(), g_blindRollR.load(),
             // blindlutkey 是 App 侧 LUT 磁盘缓存的指纹：必须把 buildBlindLutForApp
             // 吃进去的每一个参数都写进来（view/yaw/pitch/roll，左右分开），
             // 少一个就会出现"参数变了但缓存命中旧表"。改 LUT 算法时把开头的 vN 也改掉。
             blindViewFor(2), g_blindYawL.load(), blindPitchFor(2), g_blindRollL.load(),
             blindViewFor(1), g_blindYawR.load(), blindPitchFor(1), g_blindRollR.load(),
             g_viSpeed.load(), g_viGear.load(), g_viBatt.load(), g_viFuel.load(), g_viCabT.load(),
             g_viTire[0].load(), g_viTire[1].load(), g_viTire[2].load(), g_viTire[3].load(),
             g_viSpeedRaw.load(), g_impactPeak.load(), g_impactThreshold.load(),
             (int)getuid(), getuid() == 0 ? 1 : 0, selfDomain().c_str(),
             statusMountSummary().c_str(), selfCaps().c_str(),
             wiredAdbOn() ? "on" : "off", tetherOn() ? "on" : "off",
             (findRawUsb().fs.empty() ? "fuseblk/unknown" : findRawUsb().fs.c_str()),
             fileSizeOf("/vendor/lib64/libevsproxy_preload.so"),
             fileSizeOf("/vendor/etc/init/dashcamd.rc"),
             g_autoTether.load() ? 1 : 0, mobileUp() ? 1 : 0,
             g_cpuProc.load(), g_cpuPeak.load(), g_cpuSys.load(), cpuTopText().c_str(),
             encStateText().c_str());
    return buf;
}

static std::string statusText() { return buildStatusText(); }

// 给 App 的状态心跳：正在录 + 最近一段 + 存储位置
static void writeStatusHeartbeat() {
    static int64_t last = 0;
    int64_t now = monoNs();
    // 空闲时 10 秒一次（App 判过期阈值已放宽到 45 秒）；录制中保持 2 秒，状态栏/悬浮窗才跟手
    if (now - last < (recIdle() ? 10000000000LL : 2000000000LL)) return;
    last = now;

    std::string text = buildStatusText();
    // 车机差异很大：/data/media/0 在 HAL 域可能不可写，多备几处，
    // 录制目录本身一定可写（录像就是写在那里）
    std::vector<std::string> bases = {
            "/data/media/0/Android/data/com.dashcam.viewer/files",
            "/data/vendor/dashcam",
            g_dir,
            "/data/local/tmp/dashcam",
            "/data/local/tmp",
    };
    mkdir("/data/media/0/Android", 0777);
    mkdir("/data/media/0/Android/data", 0777);
    mkdir("/data/media/0/Android/data/com.dashcam.viewer", 0777);
    for (const auto& base : bases) {
        if (base.empty()) continue;
        mkdir(base.c_str(), 0777);
        std::string path = base + "/status.txt";
        FILE* f = fopen(path.c_str(), "w");
        if (f == nullptr) continue;
        fwrite(text.data(), 1, text.size(), f);
        fclose(f);
        chmod(path.c_str(), 0666);
        return;
    }
    ALOGE("dashcamd: heartbeat write failed everywhere");
}

// ---- 状态推送 @dashcam_evt ---------------------------------------------------
// App 订阅这个就不用再轮询 /status：状态一变就推一行，没变化时 30 秒一个 keepalive。
// 为什么做：App 每 2~5 秒一次 HTTP 轮询，在挂起式车机上是实打实的唤醒源（车友反馈「阻止休眠」）。
// 推送之后，App 只在状态变化时被叫醒，静止时零唤醒。
// 协议：一行 key=value，空格分隔；连接建立时立刻发一条全量快照。
static std::vector<int> g_evtFds;
static std::mutex g_evtMu;

// 变化检测用的签名（不含 epoch/fps —— 那两个每秒都在变，会把"推送"变成"每秒推一次"）
static std::string evtSig() {
    char b[160];
    snprintf(b, sizeof(b), "v=%s rec=%d paused=%d cam=%s enc=%s diskfree=%lld",
             DASHCAM_VER, g_effPaused.load() ? 0 : 1, g_paused.load() ? 1 : 0,
             statusCamState().c_str(), encStateText().c_str(),
             (long long)g_diskFree.load());
    return b;
}

static std::string evtLine() {
    char b[320];
    snprintf(b, sizeof(b), "%s epoch=%ld fps=%d\n",
             evtSig().c_str(), (long)time(nullptr), statusFps());
    return b;
}

static void evtLoop() {
    setThreadName("evt");
    int lfd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (lfd < 0) return;
    struct sockaddr_un addr {};
    addr.sun_family = AF_UNIX;
    addr.sun_path[0] = 0;
    const char* name = "dashcam_evt";
    memcpy(addr.sun_path + 1, name, strlen(name));
    const socklen_t slen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + strlen(name));
    if (bind(lfd, (struct sockaddr*)&addr, slen) != 0 || listen(lfd, 4) != 0) {
        ALOGW("dashcamd: evt socket bind/listen failed (errno=%d)", errno);
        close(lfd);
        return;
    }
    fcntl(lfd, F_SETFL, fcntl(lfd, F_GETFL, 0) | O_NONBLOCK);
    ALOGI("dashcamd: evt push server listening (@dashcam_evt)");
    std::string lastSig;
    int64_t lastSendNs = 0;
    while (g_running.load()) {
        for (;;) {
            int c = accept(lfd, nullptr, nullptr);
            if (c < 0) break;
            fcntl(c, F_SETFL, fcntl(c, F_GETFL, 0) | O_NONBLOCK);
            const std::string line = evtLine();
            if (send(c, line.data(), line.size(), MSG_NOSIGNAL) <= 0) { close(c); continue; }
            std::lock_guard<std::mutex> lk(g_evtMu);
            g_evtFds.push_back(c);
        }
        const int64_t now = monoNs();
        const std::string sig = evtSig();
        const bool keepalive = now - lastSendNs > 30LL * 1000000000LL;
        if (sig != lastSig || keepalive) {
            lastSig = sig;
            lastSendNs = now;
            const std::string line = evtLine();
            std::lock_guard<std::mutex> lk(g_evtMu);
            for (size_t i = 0; i < g_evtFds.size();) {
                if (send(g_evtFds[i], line.data(), line.size(), MSG_NOSIGNAL) <= 0) {
                    close(g_evtFds[i]);
                    g_evtFds.erase(g_evtFds.begin() + (long)i);
                } else {
                    i++;
                }
            }
        }
        usleep(recIdle() ? 2000 * 1000 : 500 * 1000);
    }
    close(lfd);
}

static std::string runCmd(const char* cmd) {
    std::string out;
    FILE* p = popen(cmd, "r");
    if (p == nullptr) return out;
    char buf[512];
    while (fgets(buf, sizeof(buf), p) != nullptr) out += buf;
    pclose(p);
    return out;
}

// ---- 转向补盲 ----
// 解析 `cmd car_service get-property-value 2970024d 0` 的输出，取最后一个整数。
// 实车编码：bytes [0,0,0,1] = 左，[0,0,0,2] = 右，[0,0,0,0] = 回正。
static int parseTurnSide(const std::string& out) {
    auto lastInt = [&](const char* key) -> int {
        size_t p = out.find(key);
        if (p == std::string::npos) return -1;
        size_t lb = out.find('[', p);
        size_t rb = lb == std::string::npos ? std::string::npos : out.find(']', lb);
        if (lb == std::string::npos || rb == std::string::npos) return -1;
        const char* s = out.c_str() + lb + 1;
        const char* e = out.c_str() + rb;
        int last = -1;
        while (s < e) {
            char* end = nullptr;
            long v = strtol(s, &end, 10);
            if (end == s) {
                s++;
                continue;
            }
            last = (int)v;
            s = end;
        }
        return last;
    };
    int v = lastInt("bytes:");
    if (v < 0) v = lastInt("int32Values:");
    if (v == 1) return 1;   // 左
    if (v == 2) return 2;   // 右
    return 0;
}

// 独立线程：只在有 App 连接时轮询，没连接就零开销
#ifdef HAVE_VHAL
#include <android/hardware/automotive/vehicle/2.0/IVehicle.h>
#include <android/hardware/automotive/vehicle/2.0/BnHwVehicleCallback.h>
using ::android::hardware::automotive::vehicle::V2_0::IVehicle;
using ::android::hardware::automotive::vehicle::V2_0::VehiclePropValue;
using ::android::hardware::automotive::vehicle::V2_0::StatusCode;

static android::sp<IVehicle> g_vhal;

/** 直接问 VHAL 要一个 int32 属性；成功返回 true */
static int g_vhalLastStatus = -1;
static std::atomic<int64_t> g_lastVhalEventNs{0};

// VHAL 回调：属性变化时推送过来，直接更新内部状态
struct VehicleCbImpl : public ::android::hardware::automotive::vehicle::V2_0::IVehicleCallback {
    ::android::hardware::Return<void> onPropertyEvent(
            const ::android::hardware::hidl_vec<VehiclePropValue>& props) override {
        g_lastVhalEventNs.store(monoNs());
        for (const auto& v : props) {
            static int evCount = 0;
            if (evCount < 20) {
                evCount++;
                ALOGI("dashcamd: vhal event #%d prop=0x%x ints=%zu bytes=%zu",
                      evCount, (unsigned)v.prop, v.value.int32Values.size(), v.value.bytes.size());
            }
            // 胎压/燃油/电池/车速：如果厂商通过 HIDL 推，就直接用（比 cmd 轮询实时）
            if (v.prop == 0x17600309 && v.value.floatValues.size() > 0) {
                float kpa = v.value.floatValues[0];
                int idx = -1;
                if (v.areaId == 1) idx = 0;
                else if (v.areaId == 2) idx = 1;
                else if (v.areaId == 4) idx = 2;
                else if (v.areaId == 8) idx = 3;
                if (idx >= 0) g_viTire[idx].store(kpa / 100.0f);
            } else if (v.prop == 0x11600307 && v.value.floatValues.size() > 0) {
                g_viFuel.store(v.value.floatValues[0] / 1000.0f);
            } else if (v.prop == 0x297001a9 && v.value.bytes.size() >= 4) {
                int b = (int)(uint8_t)v.value.bytes[3];
                if (b >= 0) g_viBatt.store(b * 0.1f);
            } else if (v.prop == 0x29700009 && v.value.bytes.size() >= 4) {
                int b = (int)(uint8_t)v.value.bytes[3];
                if (b > 0) g_viCabT.store(b * 0.1f);
            } else if (v.prop == 0x11600207 && v.value.floatValues.size() > 0) {
                float raw = v.value.floatValues[0];
                g_viSpeedRaw.store(raw);
                g_viSpeed.store(g_speedIsMsPerSec.load() ? raw * 3.6f : raw);
            }
            if (v.prop == 0x2970024d) {
                int32_t raw = 0;
                if (v.value.int32Values.size() > 0) raw = v.value.int32Values[0];
                else if (v.value.bytes.size() > 0) {
                    // 厂商把值放在 4 字节里（大端），先都算出来备用
                    int32_t be = 0, le = 0;
                    const auto& b = v.value.bytes;
                    for (size_t i = 0; i < b.size() && i < 4; i++) {
                        be = (be << 8) | (uint8_t)b[i];
                        le |= ((int32_t)(uint8_t)b[i]) << (8 * i);
                    }
                    raw = be;
                    static int lastHex = -1;
                    if (be != lastHex) {
                        lastHex = be;
                        ALOGI("dashcamd: turn raw bytes=%02x,%02x,%02x,%02x be=%d le=%d",
                              b.size() > 0 ? (unsigned)(uint8_t)b[0] : 0,
                              b.size() > 1 ? (unsigned)(uint8_t)b[1] : 0,
                              b.size() > 2 ? (unsigned)(uint8_t)b[2] : 0,
                              b.size() > 3 ? (unsigned)(uint8_t)b[3] : 0, be, le);
                    }
                }
                int side = (raw == 1) ? 1 : (raw == 2 ? 2 : 0);
                static int lastSide = -1;
                if (side != lastSide) {
                    lastSide = side;
                    g_turnSide.store(side);
                    g_vhalPushSeen.store(true);
                    ALOGI("dashcamd: turn signal -> %d (vhal push, raw=%d)", side, raw);
                }
            } else if (v.prop == 0x2970014a) {
                int32_t raw = -1;
                if (v.value.int32Values.size() > 0) raw = v.value.int32Values[0];
                else if (v.value.bytes.size() > 0) {
                    int32_t t = 0;
                    for (size_t i = 0; i < v.value.bytes.size() && i < 4; i++) {
                        t = (t << 8) | (uint8_t)v.value.bytes[i];
                    }
                    raw = t;
                }
                if (raw != g_powerMode.load()) {
                    int prev = g_powerMode.load();
                    g_powerMode.store(raw);
                    ALOGI("dashcamd: power mode -> %d (was %d)", raw, prev);
                    if (raw == 0 && prev > 0) {
                        g_powerOffSeenNs.store(monoNs());
                    } else if (raw != 0) {
                        g_powerOffSeenNs.store(0);
                        // 上电（VHAL 推送路径，实际最常走的这条）：立刻拉 EVS HAL。
                        // 等 360 触发 lazy start 要 9 秒（hwservicemanager 重试），
                        // 直接 ctl.start 约 1 秒。
                        if (prev == 0) {
                            ALOGW("dashcamd: power on (push) -> start EVS HAL eagerly, re-arm camera");
                            // 必须同时把"想要相机"复位：下电时 powerOffLoop 会置 false 并释放相机，
                            // 如果这里只拉引擎不复位，相机永远不重开（录不了、要重装才好）。
                            g_screenOff.store(false);
                            g_camWanted.store(true);
                            ctl().startEngine();
                        }
                    }
                }
            } else if (v.prop == 0x11400401) {
                int32_t raw = 0;
                if (v.value.int32Values.size() > 0) raw = v.value.int32Values[0];
                else if (v.value.bytes.size() > 0) {
                    for (size_t i = 0; i < v.value.bytes.size() && i < 4; i++) {
                        raw = (raw << 8) | (uint8_t)v.value.bytes[i];   // 大端
                    }
                }
                if (raw != g_gearValue.load()) {
                    g_gearValue.store(raw);
                    ALOGI("dashcamd: gear -> %d (vhal push)", raw);
                }
            }
        }
        return ::android::hardware::Void();
    }
    ::android::hardware::Return<void> onPropertySet(const VehiclePropValue&) override {
        return ::android::hardware::Void();
    }
    ::android::hardware::Return<void> onPropertySetError(
            ::android::hardware::automotive::vehicle::V2_0::StatusCode,
            int32_t, int32_t) override {
        return ::android::hardware::Void();
    }
};

static android::sp<VehicleCbImpl> g_vhalImpl;      // 纯实现（保活）
static android::sp<::android::hardware::automotive::vehicle::V2_0::IVehicleCallback> g_vhalCb;

/** 订阅两个属性（转向灯 + 档位），变化时主动推送 */
static void vhalSubscribe() {
    if (g_vhal == nullptr) return;
    using ::android::hardware::automotive::vehicle::V2_0::SubscribeOptions;
    using ::android::hardware::automotive::vehicle::V2_0::SubscribeFlags;
    // 订阅只是备用通道：厂商这些属性只走 CarService 下发，HIDL 回调实际收不到事件，
    // 真正可用的仍是 cmd 轮询（见 turnSignalLoop）
    g_vhalImpl = new VehicleCbImpl();
    g_vhalCb = g_vhalImpl;
    std::vector<SubscribeOptions> opts;
    for (int32_t id : {0x2970024d, 0x11400401, 0x2970014a,
                       0x17600309, 0x11600307, 0x297001a9, 0x29700009, 0x11600207}) {
        SubscribeOptions o = {};
        o.propId = id;
        o.sampleRate = 0;              // 变化上报型：sampleRate 填 0
        o.flags = SubscribeFlags::EVENTS_FROM_CAR;
        opts.push_back(o);
    }
    auto st = g_vhal->subscribe(g_vhalCb, opts);
    if (st.isOk()) {
        ALOGI("dashcamd: vhal subscribe ok, status=%d", (int)st.withDefault(
                ::android::hardware::automotive::vehicle::V2_0::StatusCode::TRY_AGAIN));
    } else {
        ALOGW("dashcamd: vhal subscribe failed (transport error)");
    }
}

static bool vhalGetFloat(int32_t propId, int32_t areaId, float& out) {
    if (g_vhal == nullptr) return false;
    VehiclePropValue req = {};
    req.prop = propId;
    req.areaId = areaId;
    bool ok = false;
    auto ret = g_vhal->get(req, [&](StatusCode st, const VehiclePropValue& v) {
        if (st != StatusCode::OK) return;
        if (v.value.floatValues.size() > 0) {
            out = v.value.floatValues[0];
            ok = true;
        } else if (v.value.int32Values.size() > 0) {
            out = (float)v.value.int32Values[0];
            ok = true;
        }
    });
    return ret.isOk() && ok;
}

static bool vhalGetInt32(int32_t propId, int32_t areaId, int32_t& out) {
    if (g_vhal == nullptr) return false;
    VehiclePropValue req = {};
    req.prop = propId;
    req.areaId = areaId;
    req.value.int32Values.resize(1);   // 有些 VHAL 会按这个判断类型
    req.value.int32Values[0] = 0;
    bool ok = false;
    auto ret = g_vhal->get(req, [&](StatusCode st, const VehiclePropValue& v) {
        g_vhalLastStatus = (int)st;
        if (st != StatusCode::OK) return;
        if (v.value.int32Values.size() > 0) {
            out = v.value.int32Values[0];
            ok = true;
        } else if (v.value.bytes.size() > 0) {
            // 厂商的灯/挡属性走 bytes（小端），不放在 int32Values 里
            const auto& b = v.value.bytes;
            int32_t v32 = 0;
            for (size_t i = 0; i < b.size() && i < 4; i++) {
                v32 |= ((int32_t)(uint8_t)b[i]) << (8 * i);
            }
            out = v32;
            ok = true;
        }
    });
    if (!ret.isOk()) g_vhalLastStatus = -2;
    return ret.isOk() && ok;
}
#endif

// 解析转向灯原始值：0 无、1 左、2 右
static bool vhalSetInt32(int32_t propId, int32_t areaId, int32_t val) {
    if (g_vhal == nullptr) return false;
    VehiclePropValue v = {};
    v.prop = propId;
    v.areaId = areaId;
    v.timestamp = 0;
    v.value.int32Values.resize(1);
    v.value.int32Values[0] = val;
    auto st = g_vhal->set(v);
    bool ok = st.isOk() &&
              st.withDefault(::android::hardware::automotive::vehicle::V2_0::StatusCode::TRY_AGAIN) ==
              ::android::hardware::automotive::vehicle::V2_0::StatusCode::OK;
    ALOGI("dashcamd: vhal set 0x%x = %d -> %s", (unsigned)propId, val, ok ? "OK" : "FAIL");
    return ok;
}

static int parseTurnSideValue(int32_t v) {
    if (v == 0) return 0;
    if (v == 1) return 1;
    if (v == 2) return 2;
    return 0;
}


// 车辆信息轮询：车速/档位/电量/油量/车内温度/胎压（2 秒一次，走 VHAL get，比 cmd 便宜）
static std::string viGearLetter(int g) {
    // 实车核对：raw=1 时 EVCC 显示 P（2026-11-20）
    switch (g) {
        case 1: return "P";
        case 2: return "R";
        case 3: return "N";
        case 4: return "D";
        case 8: return "D";
        default: return "-";
    }
}

// 一次性把 5 个属性 + 4 个胎压读回来（以前是 6~7 次 popen，每 3 秒 fork 一堆 cmd 进程）
static std::string carPropsBatch() {
    const char* cmd =
        "unset LD_PRELOAD; C=/system/bin/cmd; "
        "$C car_service get-property-value 11600207 0; "
        "$C car_service get-property-value 2970017b 0; "
        "$C car_service get-property-value 11400401 0; "
        "$C car_service get-property-value 297001a9 0; "
        "$C car_service get-property-value 11600307 0; "
        "$C car_service get-property-value 29700009 0; "
        "$C car_service get-property-value 17600309 1; "
        "$C car_service get-property-value 17600309 2; "
        "$C car_service get-property-value 17600309 4; "
        "$C car_service get-property-value 17600309 8; "
        "2>/dev/null";
    std::string out;
    FILE* f = popen(cmd, "r");
    if (f == nullptr) return out;
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) out.append(buf, n);
    pclose(f);
    return out;
}

/** 从批量输出里取某个属性（可能有多块，取第 which 个；-1 = 最后一个） */
static bool carBlock(const std::string& all, const char* propHex, int which, std::string& out) {
    std::string tag = std::string("Property:0x") + propHex;
    size_t pos = 0;
    std::vector<std::string> blocks;
    while ((pos = all.find("Property:", pos)) != std::string::npos) {
        size_t eol = all.find('\n', pos);
        blocks.push_back(all.substr(pos, eol == std::string::npos ? std::string::npos : eol - pos));
        pos = (eol == std::string::npos) ? all.size() : eol + 1;
    }
    std::vector<std::string> hits;
    for (const auto& b : blocks) if (b.rfind(tag, 0) == 0) hits.push_back(b);
    if (hits.empty()) return false;
    int idx = (which < 0) ? (int)hits.size() - 1 : which;
    if (idx < 0 || idx >= (int)hits.size()) return false;
    out = hits[idx];
    return true;
}

// 取 bytes: [a, b, c, d] 的最后一个字节（厂商把值放大端最后一个字节）
static int carPropLastByte(const std::string& out) {
    size_t b = out.find("bytes: [");
    if (b == std::string::npos) return -1;
    b += 8;
    size_t e = out.find(']', b);
    if (e == std::string::npos) return -1;
    int last = -1;
    std::string nums = out.substr(b, e - b);
    size_t pos = 0;
    while (pos < nums.size()) {
        size_t comma = nums.find(',', pos);
        std::string tok = nums.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
        last = atoi(tok.c_str());
        if (comma == std::string::npos) break;
        pos = comma + 1;
    }
    return last;
}

static bool carPropFloat(const std::string& out, float& v) {
    size_t b = out.find("floatValues: [");
    if (b == std::string::npos) return false;
    b += 14;
    v = (float)atof(out.c_str() + b);
    return true;
}

static bool carPropInt(const std::string& out, int& v) {
    size_t b = out.find("int32Values: [");
    if (b == std::string::npos) return false;
    b += 14;
    if (b >= out.size() || out[b] == ']') return false;
    v = atoi(out.c_str() + b);
    return true;
}

/** 从 `bytes: [a, b, c, d]` 里取 16 位大端值（4 字节取后两个，2 字节取两个） */
static bool carPropBytesU16(const std::string& out, int& v) {
    size_t b = out.find("bytes: [");
    if (b == std::string::npos) return false;
    b += 8;
    size_t e = out.find(']', b);
    if (e == std::string::npos) return false;
    std::vector<int> nums;
    const char* p = out.c_str() + b;
    while (p < out.c_str() + e) {
        while (p < out.c_str() + e && (*p == ' ' || *p == ',')) p++;
        if (p >= out.c_str() + e) break;
        nums.push_back(atoi(p));
        while (p < out.c_str() + e && *p != ',' && *p != ' ') p++;
    }
    // car_service 输出的 bytes 是 Java byte（有符号），0xB0 会打印成 -80，必须 &0xFF
    if (nums.size() == 4) v = ((nums[2] & 0xFF) << 8) | (nums[3] & 0xFF);
    else if (nums.size() == 2) v = ((nums[0] & 0xFF) << 8) | (nums[1] & 0xFF);
    else return false;
    return true;
}

static void vehicleInfoLoop() {
    setThreadName("vehicle");
    for (int i = 0; i < 4; i++) g_viTire[i].store(-1);
    while (g_running.load()) {
        if (!g_viEnabled.load()) {
            sleep(5);
            continue;
        }
        std::string all = carPropsBatch();
        std::string blk;
        // 车速：这台车标准属性 0x11600207 一直是 0（实车验证：行进中水印仍 0km/h），
        // 真正有数据的是厂商属性 0x2970017b（ESC_VehicleSpeed）：
        // bytes [0,0,c,d] 大端 = raw，raw/16 = km/h（实测 raw 584 对应 36~37 km/h）。
        bool speedOk = false;
        if (carBlock(all, "2970017b", 0, blk)) {
            int raw = 0;
            if (carPropBytesU16(blk, raw) && raw >= 0) {
                float kmh = raw / 16.0f;
                if (kmh >= 0.0f && kmh < 400.0f) {
                    static int lastLogRaw = -1;
                    if (raw != lastLogRaw) {
                        lastLogRaw = raw;
                        ALOGI("dashcamd: 厂商车速 raw=%d -> %.1f km/h", raw, kmh);
                    }
                    g_viSpeedRaw.store(kmh);
                    g_viSpeed.store(kmh);
                    g_speedKmh.store(kmh);
                    speedOk = true;
                }
            }
        }
        if (!speedOk && carBlock(all, "11600207", 0, blk)) {
            float v = 0;
            if (carPropFloat(blk, v)) {
                g_viSpeedRaw.store(v);
                g_viSpeed.store(g_speedIsMsPerSec.load() ? v * 3.6f : v);
            }
        }
        if (carBlock(all, "11400401", 0, blk)) {
            int v = 0;
            if (carPropInt(blk, v)) g_viGear.store(v);
        }
        if (carBlock(all, "297001a9", 0, blk)) {
            int b = carPropLastByte(blk);
            if (b < 0) b += 256;
            if (b >= 0 && b <= 1000) g_viBatt.store(b * 0.1f);
        }
        if (carBlock(all, "11600307", 0, blk)) {
            float v = 0;
            if (carPropFloat(blk, v)) g_viFuel.store(v / 1000.0f);
        }
        if (carBlock(all, "29700009", 0, blk)) {
            int b = carPropLastByte(blk);
            if (b < 0) b += 256;
            if (b > 0 && b < 1000) g_viCabT.store(b * 0.1f);
        }
        for (int i = 0; i < 4; i++) {
            std::string tb;
            if (carBlock(all, "17600309", i, tb)) {
                float v = 0;
                if (carPropFloat(tb, v)) g_viTire[i].store(v / 100.0f);
            }
        }

        char batt[24] = "--", fuel[24] = "--", cab[24] = "--", tire[48] = "--";
        char spd[24] = "--";
        float sp = g_viSpeed.load(), bt = g_viBatt.load(), fl = g_viFuel.load();
        float ct = g_viCabT.load();
        if (sp >= 0) snprintf(spd, sizeof(spd), "%.0fkm/h", sp);
        if (bt >= 0) snprintf(batt, sizeof(batt), "%.1f%%", bt);
        if (fl >= 0) snprintf(fuel, sizeof(fuel), "%.1fL", fl);
        if (ct > -50) snprintf(cab, sizeof(cab), "%.1fC", ct);
        if (g_viTire[0].load() >= 0) {
            snprintf(tire, sizeof(tire), "%.1f/%.1f/%.1f/%.1f",
                     g_viTire[0].load(), g_viTire[1].load(),
                     g_viTire[2].load(), g_viTire[3].load());
        }
        std::string line;
        if (g_wmSpeed.load()) { line += spd; line += ' '; }
        if (g_wmGear.load()) { line += viGearLetter(g_viGear.load()); line += "  "; }
        if (g_wmBatt.load()) { line += "BAT "; line += batt; line += "  "; }
        if (g_wmFuel.load()) { line += "FUEL "; line += fuel; line += "  "; }
        if (g_wmTemp.load()) { line += "CAB "; line += cab; line += "  "; }
        if (g_wmTire.load()) { line += "TIRE "; line += tire; }
        while (!line.empty() && (line.back() == ' ')) line.pop_back();
        std::string cur = line;
        static std::string last;
        if (cur != last) {
            last = cur;
            ALOGI("dashcamd: 车辆信息 %s", cur.c_str());
        }
        // 无条件设置：水印对象可能在轮询线程起来之后才创建，早先那次会丢；
        // setVehicle 内部字符串没变会直接返回，开销可以忽略。
        for (int i = 0; i < NCH; i++) {
            if (g_wm[i] != nullptr) g_wm[i]->setVehicle(cur);
        }
        sleep(3);
    }
}

static void turnSignalLoop() {
    setThreadName("turn");
    int last = -1;
    while (g_blindRun.load()) {
        // 档位/倒车必须一直读：以前这段在"没有客户端"判断之后，
        // 悬浮窗没连上时完全不读档位，倒车触发就永远不生效。
#ifdef HAVE_VHAL
        {
            static int lastGear2 = -1;
            int32_t gear2 = 0;
            if (g_vhal != nullptr && vhalGetInt32(0x11400401, 0, gear2) && gear2 != lastGear2) {
                lastGear2 = gear2;
                g_gearValue.store(gear2);
                g_reverse.store(gear2 == 2 ? 1 : 0);   // VHAL: 1=N 2=R 4=P 8=D
                ALOGI("dashcamd: gear -> %d (vhal), reverse=%d", gear2, g_reverse.load());
            }
        }
#endif
#ifdef HAVE_VHAL
        {
            // 档位变化日志（用于确认 VHAL 映射：1=P/N 2=R 4=P 8=D）
            static int lastGear = -1;
            int32_t gear = 0;
            if (g_vhal != nullptr && vhalGetInt32(0x11400401, 0, gear) && gear != lastGear) {
                lastGear = gear;
                g_gearValue.store(gear);
                g_reverse.store(gear == 2 ? 1 : 0);   // 2 = R
                ALOGI("dashcamd: gear -> %d (vhal)", gear);
            }
            float sp = 0.0f;
            if (g_vhal != nullptr && vhalGetFloat(0x11600207, 0, sp)) {
                g_speedKmh.store(sp < 0 ? 0 : sp);
            }
        }
        {
            int32_t v = 0;
            if (g_vhal != nullptr && vhalGetInt32(0x2970024d, 0, v)) {
                int side = parseTurnSideValue(v);
                if (side != last) {
                    ALOGI("dashcamd: turn signal -> %d (vhal)", side);
                    g_turnSide.store(side);
                    last = side;
                }
                usleep(120 * 1000);   // VHAL 读取几乎不耗 CPU，8Hz 让转向响应更快
                continue;
            }
        }
#endif
        int64_t t0 = monoNs();
        std::string out = runCmd(
                "unset LD_PRELOAD; /system/bin/cmd car_service get-property-value 2970024d 0 2>/dev/null");
        int64_t costMs = (monoNs() - t0) / 1000000;
        static int64_t slowLog = 0;
        if (costMs > 80 && monoNs() - slowLog > 30000000000LL) {
            slowLog = monoNs();
            ALOGW("dashcamd: turn poll slow %lldms (cmd 启动开销)", (long long)costMs);
        }
        int side = parseTurnSide(out);
        if (side != last) {
            ALOGI("dashcamd: turn signal -> %d (0=none 1=left 2=right)", side);
            g_turnSide.store(side);
            last = side;
        }
        usleep(320 * 1000);  // ~3Hz：每次都要 fork 一个 cmd 进程，不能太密
    }
}

static inline uint16_t yuvToRgb565(int y, int u, int v) {
    int c = y - 16;
    int d = u - 128;
    int e = v - 128;
    int r = (298 * c + 409 * e + 128) >> 8;
    int g = (298 * c - 100 * d - 208 * e + 128) >> 8;
    int b = (298 * c + 516 * d + 128) >> 8;
    r = r < 0 ? 0 : (r > 255 ? 255 : r);
    g = g < 0 ? 0 : (g > 255 ? 255 : g);
    b = b < 0 ? 0 : (b > 255 ? 255 : b);
    return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}

// 从 1280x3200 行交错全景帧里抽一路，缩放成 480x300 RGB565
static void blindFromPanorama(const uint8_t* frame, int cam, std::vector<uint16_t>& out) {
    int BLIND_W = 760, BLIND_H = 475;
    blindDims(g_blindSize.load(), BLIND_W, BLIND_H);
    out.resize((size_t)BLIND_W * BLIND_H);
    const int stepX = (CH_W >= BLIND_W * 2) ? 2 : 1;
    const int stepY = (CH_H >= BLIND_H * 2) ? 2 : 1;
    for (int y = 0; y < BLIND_H; y++) {
        int sy = y * CH_H / BLIND_H;
        const uint8_t* row = frame + (size_t)(cam + sy * NCH) * CAM_W * 2;
        const uint8_t* row2 = row + (size_t)NCH * CAM_W * 2;   // 下一行（同一路）
        bool has2 = (sy + 1 < CH_H);
        uint16_t* drow = out.data() + (size_t)y * BLIND_W;
        for (int x = 0; x < BLIND_W; x++) {
            int sx = x * CH_W / BLIND_W;
            const uint8_t* q = row + (size_t)(sx & ~1) * 2;
            int Y = row[(size_t)sx * 2], U = q[1], V = q[3];
            if (stepX == 2 || (stepY == 2 && has2)) {
                // 2x2 平均，减少缩小后的锯齿
                int y2 = row[(size_t)std::min(sx + 1, CH_W - 1) * 2];
                int sumY = Y + y2, nY = 2;
                int sumU = U, sumV = V, nUV = 1;
                if (stepY == 2 && has2) {
                    const uint8_t* q2 = row2 + (size_t)(sx & ~1) * 2;
                    sumY += row2[(size_t)sx * 2] + row2[(size_t)std::min(sx + 1, CH_W - 1) * 2];
                    nY += 2;
                    sumU += q2[1]; sumV += q2[3]; nUV++;
                }
                Y = sumY / nY; U = sumU / nUV; V = sumV / nUV;
            }
            drow[x] = yuvToRgb565(Y, U, V);
        }
    }
}

// ==================== 补盲几何矫正（1.3.0） ====================
// 内参直接读车机原厂标定，不写死常量：
//   /persist/calibration/navi/evs/evsrenderengine/avm/cal/SViewCamLens.txt
// 该文件 calib_type="OpenCV" 且给出 k1..k4 ⇒ cv::fisheye 的 Kannala-Brandt 模型：
//   θ = atan2(hypot(x,y), z),  θd = θ(1 + k1θ² + k2θ⁴ + k3θ⁶ + k4θ⁸)
// 实测：四路水平半视场 ≈98°，对角 θ≈123–129° 已超出物理视场（原图四角本来就是黑的）。
struct FisheyeCam {
    bool ok = false;
    float fx = 0, fy = 0, cx = 0, cy = 0, k1 = 0, k2 = 0, k3 = 0, k4 = 0;
};
static FisheyeCam g_fe[4];               // 0=后 1=右 2=左 3=前（cam index 顺序）
static const char* kLensPath =
    "/persist/calibration/navi/evs/evsrenderengine/avm/cal/SViewCamLens.txt";
static bool g_feTried = false;

// 解析 cam_param { ... } 块；name 里含 front/rear/left/right 决定落到哪一路。
static bool parseFisheyeCalib(const char* path) {
    FILE* f = fopen(path, "r");
    if (f == nullptr) {
        ALOGW("dashcamd: 读不到标定 %s（补盲退回原图）", path);
        return false;
    }
    std::string s;
    char b[2048];
    size_t n;
    while ((n = fread(b, 1, sizeof(b), f)) > 0) s.append(b, n);
    fclose(f);

    static const char* keys[8] = {"fx", "fy", "cx", "cy", "k1", "k2", "k3", "k4"};
    size_t pos = 0;
    int found = 0;
    while ((pos = s.find("cam_param", pos)) != std::string::npos) {
        size_t end = s.find('}', pos);
        if (end == std::string::npos) break;
        std::string blk = s.substr(pos, end - pos);
        pos = end + 1;

        int idx = -1;
        size_t np = blk.find("name:");
        if (np != std::string::npos) {
            np += 5;
            while (np < blk.size() && (blk[np] == ' ' || blk[np] == '\t')) np++;
            size_t e = np;
            while (e < blk.size() && (isalnum((unsigned char)blk[e]) || blk[e] == '_')) e++;
            std::string name = blk.substr(np, e - np);
            if (name.find("front") != std::string::npos) idx = 3;
            else if (name.find("rear") != std::string::npos) idx = 0;
            else if (name.find("left") != std::string::npos) idx = 2;
            else if (name.find("right") != std::string::npos) idx = 1;
        }
        if (idx < 0) continue;

        FisheyeCam c;
        float v[8] = {0};
        bool got = true;
        for (int i = 0; i < 8; i++) {
            std::string k = std::string(keys[i]) + ":";
            size_t p = blk.find(k);
            if (p == std::string::npos) { got = false; break; }
            v[i] = (float)atof(blk.c_str() + p + k.size());
        }
        if (!got) continue;
        c.ok = true;
        c.fx = v[0]; c.fy = v[1]; c.cx = v[2]; c.cy = v[3];
        c.k1 = v[4]; c.k2 = v[5]; c.k3 = v[6]; c.k4 = v[7];
        g_fe[idx] = c;
        found++;
    }
    if (found) ALOGI("dashcamd: 读入 %d 路鱼眼内参 (%s)", found, path);
    return found > 0;
}

#define BLIND_LUT_BAD (-32768)
struct BlindLut {
    int w = 0, h = 0, cam = -1, view = -1, yaw = 0, pitch = 0, roll = 0;
    std::vector<int16_t> mx, my;         // 源坐标，1/4 px 定点
    bool valid() const { return !mx.empty(); }
};
// 按相机各缓存一份：双路补盲一帧里要先算左(cam2)再算右(cam1)，
// 共用一份缓存会互相顶掉 → 每帧重建两次 LUT（每次几十毫秒），倒车/360 弹出时 CPU 直接飙满。
static BlindLut g_lut[4];

// 预先算好「输出像素 → 源像素」的映射表；改动视角时重算一次（几毫秒），逐帧只查表。
// 按指定视场建表；返回落在镜头有效圆外的像素数（用于自动收窄）。
static size_t buildBlindLutAt(int camIdx, int w, int h, int yawDeg, int pitchDeg, int rollDeg, float hfov) {
    g_lut[camIdx].mx.clear();
    g_lut[camIdx].my.clear();
    g_lut[camIdx].w = w; g_lut[camIdx].h = h; g_lut[camIdx].cam = camIdx; g_lut[camIdx].yaw = yawDeg; g_lut[camIdx].pitch = pitchDeg;
    g_lut[camIdx].roll = rollDeg;
    const FisheyeCam& c = g_fe[camIdx];
    if (!c.ok) return (size_t)-1;

    const float kPi = 3.14159265358979f;
    const float f = 0.5f * (float)w / tanf(hfov * 0.5f * kPi / 180.0f);
    const float yaw = (float)yawDeg * kPi / 180.0f;
    const float pitch = (float)pitchDeg * kPi / 180.0f;
    const float roll = (float)rollDeg * kPi / 180.0f;
    const float cr = cosf(roll), sr = sinf(roll);
    const float cyw = cosf(yaw), syw = sinf(yaw);
    const float cp = cosf(pitch), sp = sinf(pitch);

    g_lut[camIdx].mx.resize((size_t)w * h);
    g_lut[camIdx].my.resize((size_t)w * h);
    for (int v = 0; v < h; v++) {
        const float yv0 = ((float)v + 0.5f - h * 0.5f) / f;
        for (int u = 0; u < w; u++) {
            const float xv0 = ((float)u + 0.5f - w * 0.5f) / f;
            // 画面倾角：先绕光轴转一下再投影（正的 deg = 画面逆时针转）
            const float xv = cr * xv0 + sr * yv0;
            const float yv = -sr * xv0 + cr * yv0;
            // p_cam = R · (x, y, 1)，R = Ry(yaw) · Rx(pitch)
            const float xc = cyw * xv + syw * sp * yv + syw * cp;
            const float yc = cp * yv - sp;
            const float zc = -syw * xv + cyw * sp * yv + cyw * cp;
            const float r = sqrtf(xc * xc + yc * yc);
            const float th = atan2f(r, zc);
            int16_t mxv = BLIND_LUT_BAD, myv = BLIND_LUT_BAD;
            // th < 1.9rad(≈109°)：再往外是多项式外推区，会翻边
            if (zc > 1e-4f && th < 1.9f) {
                const float t2 = th * th;
                const float td = th * (1.0f + t2 * (c.k1 + t2 * (c.k2
                                          + t2 * (c.k3 + t2 * c.k4))));
                const float s = (r > 1e-6f) ? td / r : 0.0f;
                const float su = c.fx * xc * s + c.cx;
                const float sv = c.fy * yc * s + c.cy;
                if (su >= 0 && su <= CH_W - 1 && sv >= 0 && sv <= CH_H - 1) {
                    mxv = (int16_t)lrintf(su * 4.0f);
                    myv = (int16_t)lrintf(sv * 4.0f);
                }
            }
            g_lut[camIdx].mx[(size_t)v * w + u] = mxv;
            g_lut[camIdx].my[(size_t)v * w + u] = myv;
        }
    }
    size_t bad = 0;
    for (int16_t v : g_lut[camIdx].mx) if (v == BLIND_LUT_BAD) bad++;
    return bad;
}

// 视锥越往外拨（yaw 越大），越容易越过镜头有效圆（θ≈98°）而在画面角落露黑。
// 这里按 3° 步长自动收窄视场，直到黑边基本消失；用户只管拨方向，不用管视场。
static bool buildBlindLut(int camIdx, int w, int h, int view, int yawDeg, int pitchDeg, int rollDeg) {
    // 0=原图（不走这里） 1=标准 95° 2=广角 125°
    float hfov = (g_blindFov.load() > 0) ? (float)g_blindFov.load()
                                         : ((view == 2) ? 125.0f : 95.0f);
    for (int i = 0; i < 16; i++) {
        size_t bad = buildBlindLutAt(camIdx, w, h, yawDeg, pitchDeg, rollDeg, hfov);
        if (bad == (size_t)-1) return false;
        if (bad < 200) {                       // 36 万像素里允许几个边缘点
            if (i > 0) ALOGI("dashcamd: blind 视场自动收窄 %d° -> %.0f°（避免露黑）",
                             (view == 2) ? 125 : 95, hfov);
            g_lut[camIdx].view = view;         // 必须回填，否则缓存判定永远不命中 → 每帧重建
            return true;
        }
        hfov -= 3.0f;
        if (hfov < 60.0f) break;
    }

    return g_lut[camIdx].valid();
}

// GPU 去畸变用：把映射表编码成 RGBA8（x/y 各 16 位，单位 1/4 px；0xFFFF 表示无效点）
static bool buildBlindLutForApp(int camIdx, int w, int h, int view, int yawDeg, int pitchDeg,
                                int rollDeg, std::vector<uint8_t>& out, int& outW, int& outH) {
    outW = w;
    outH = h;
    out.resize((size_t)w * h * 4);
    if (view == 0) {
        // 原图模式：整幅 1280x800 等比缩放到 w x h（1/4 px 定点），不做几何校正
        for (int y = 0; y < h; y++) {
            for (int x = 0; x < w; x++) {
                uint16_t sx = (uint16_t)(((long long)x * 4 * 1280 + w / 2) / w);
                uint16_t sy = (uint16_t)(((long long)y * 4 * 800 + h / 2) / h);
                uint8_t* p = out.data() + ((size_t)y * w + x) * 4;
                p[0] = (uint8_t)(sx & 0xff);
                p[1] = (uint8_t)(sx >> 8);
                p[2] = (uint8_t)(sy & 0xff);
                p[3] = (uint8_t)(sy >> 8);
            }
        }
        return true;
    }
    if (!parseFisheyeCalib(kLensPath)) return false;
    if (g_blindLutDirty.load() != 0) {
        g_blindLutDirty.store(0);
        g_lut[camIdx].w = -1;
    }
    BlindLut& lut = g_lut[camIdx];
    if (!lut.valid() || lut.w != w || lut.h != h || lut.cam != camIdx || lut.view != view
        || lut.yaw != yawDeg || lut.pitch != pitchDeg || lut.roll != rollDeg) {
        if (!buildBlindLut(camIdx, w, h, view, yawDeg, pitchDeg, rollDeg)) return false;
    }
    if (!lut.valid() || lut.mx.size() < (size_t)w * h) return false;
    for (size_t i = 0; i < (size_t)w * h; i++) {
        int16_t mx = lut.mx[i];
        int16_t my = lut.my[i];
        uint16_t ux = (mx == BLIND_LUT_BAD) ? 0xFFFF : (uint16_t)mx;
        uint16_t uy = (my == BLIND_LUT_BAD) ? 0xFFFF : (uint16_t)my;
        uint8_t* p = out.data() + i * 4;
        p[0] = (uint8_t)(ux & 0xff);
        p[1] = (uint8_t)(ux >> 8);
        p[2] = (uint8_t)(uy & 0xff);
        p[3] = (uint8_t)(uy >> 8);
    }
    return true;
}

// ---------------- 极简 H264 -> MP4（给手机浏览器直接播放） ----------------
namespace {
struct Box {
    std::vector<uint8_t> d;
    void u8(int v) { d.push_back((uint8_t)v); }
    void u16(int v) { u8(v >> 8); u8(v); }
    void u32(uint32_t v) { u8(v >> 24); u8(v >> 16); u8(v >> 8); u8(v); }
    void raw(const void* p, size_t n) { const uint8_t* b = (const uint8_t*)p; d.insert(d.end(), b, b + n); }
    void str(const char* s) { raw(s, strlen(s)); }
    // 容器：只有 size + type
    size_t begin(const char* type) {
        size_t at = d.size();
        u32(0);
        raw(type, 4);
        return at;
    }
    // full box：size + type + version(1) + flags(3)
    size_t beginFull(const char* type, int ver = 0, int flags = 0) {
        size_t at = begin(type);
        u8(ver); u8(flags >> 16); u8(flags >> 8); u8(flags);
        return at;
    }
    void end(size_t at) {
        uint32_t sz = (uint32_t)(d.size() - at);
        d[at] = sz >> 24; d[at + 1] = sz >> 16; d[at + 2] = sz >> 8; d[at + 3] = sz;
    }
};
}

// 从 Annex-B 里取出 SPS/PPS 与每个 VCL 采样
static bool h264ToMp4(const std::string& path, std::vector<uint8_t>& out,
                      int width, int height, int fps) {
    FILE* f = fopen(path.c_str(), "rb");
    if (f == nullptr) return false;
    std::vector<uint8_t> buf;
    {
        fseek(f, 0, SEEK_END);
        long n = ftell(f);
        fseek(f, 0, SEEK_SET);
        if (n <= 0 || n > 200 * 1024 * 1024L) { fclose(f); return false; }
        buf.resize((size_t)n);
        if (fread(buf.data(), 1, buf.size(), f) != buf.size()) { fclose(f); return false; }
        fclose(f);
    }

    // 先找出所有起始码的位置（区分 3/4 字节），避免把起始码算进 NAL
    std::vector<size_t> scStart;   // 起始码第一个字节的位置
    for (size_t i = 0; i + 3 <= buf.size(); ) {
        if (buf[i] == 0 && buf[i + 1] == 0 && buf[i + 2] == 1) {
            size_t sc = (i > 0 && buf[i - 1] == 0) ? i - 1 : i;
            scStart.push_back(sc);
            i += 3;
        } else {
            i++;
        }
    }
    if (scStart.empty()) return false;

    std::vector<std::pair<size_t, size_t>> nal;  // (数据起点, 长度)
    for (size_t k = 0; k < scStart.size(); k++) {
        size_t sc = scStart[k];
        size_t begin = (buf[sc + 2] == 1) ? sc + 3 : sc + 4;
        size_t end = (k + 1 < scStart.size()) ? scStart[k + 1] : buf.size();
        while (end > begin && buf[end - 1] == 0) end--;   // trailing_zero_8bits
        if (end > begin) nal.emplace_back(begin, end - begin);
    }

    std::vector<uint8_t> sps, pps;
    std::vector<std::pair<size_t, size_t>> samples;
    std::vector<int> syncSamples;   // 1-based 关键帧序号
    for (auto& n : nal) {
        int type = buf[n.first] & 0x1f;
        if (type == 7 && sps.empty()) sps.assign(buf.begin() + n.first, buf.begin() + n.first + n.second);
        else if (type == 8 && pps.empty()) pps.assign(buf.begin() + n.first, buf.begin() + n.first + n.second);
        else if (type == 1 || type == 5) {
            if (type == 5) syncSamples.push_back((int)samples.size() + 1);
            samples.emplace_back(n.first, n.second);
        }
    }
    if (sps.empty() || pps.empty() || samples.empty()) return false;

    const uint32_t timescale = 1000;
    const uint32_t delta = 1000 / (fps > 0 ? fps : 25);
    const uint32_t dur = timescale * 0 + delta * (uint32_t)samples.size();

    // ---- ftyp ----
    Box ftyp;
    { size_t a = ftyp.begin("ftyp"); ftyp.str("isom"); ftyp.u32(512);
      ftyp.str("isom"); ftyp.str("iso2"); ftyp.str("avc1"); ftyp.str("mp41"); ftyp.end(a); }

    // ---- moov ----
    Box moov;
    {
        size_t a = moov.begin("moov");
        { size_t b = moov.beginFull("mvhd"); moov.u32(0); moov.u32(0); moov.u32(timescale); moov.u32(dur);
          moov.u32(0x00010000); moov.u16(0x0100); moov.u16(0); moov.u32(0); moov.u32(0);
          // 空矩阵 + 预定义 + next track id
          uint32_t m[9] = {0x00010000,0,0,0,0x00010000,0,0,0,0x40000000};
          for (uint32_t v : m) moov.u32(v);
          for (int k = 0; k < 6; k++) moov.u32(0);
          moov.u32(2); moov.end(b); }
        { size_t b = moov.begin("trak");
          { size_t c = moov.beginFull("tkhd", 0, 3); moov.u32(0); moov.u32(0); moov.u32(1); moov.u32(0);
            moov.u32(dur); for (int k = 0; k < 2; k++) moov.u32(0);
            moov.u16(0); moov.u16(0); moov.u16(0); moov.u16(0);
            uint32_t m[9] = {0x00010000,0,0,0,0x00010000,0,0,0,0x40000000};
            for (uint32_t v : m) moov.u32(v);
            moov.u32((uint32_t)width << 16); moov.u32((uint32_t)height << 16); moov.end(c); }
          { size_t c = moov.begin("mdia");
            { size_t e = moov.beginFull("mdhd"); moov.u32(0); moov.u32(0); moov.u32(timescale);
              moov.u32(dur); moov.u16(0x55c4); moov.u16(0); moov.end(e); }
            { size_t e = moov.beginFull("hdlr"); moov.u32(0); moov.str("vide"); moov.u32(0);
              moov.u32(0); moov.u32(0); moov.str("VideoHandler"); moov.u8(0); moov.end(e); }
            { size_t e = moov.begin("minf");
              { size_t g = moov.beginFull("vmhd", 0, 1); moov.u16(0); moov.u16(0); moov.u16(0);
                moov.u16(0); moov.end(g); }
              { size_t g = moov.begin("dinf");
                { size_t h = moov.beginFull("dref"); moov.u32(1);
                  { size_t q = moov.beginFull("url ", 0, 1); moov.end(q); }
                  moov.end(h); }
                moov.end(g); }
              { size_t g = moov.begin("stbl");
                { size_t h = moov.beginFull("stsd"); moov.u32(1);
                  { size_t q = moov.begin("avc1"); moov.u32(0); moov.u16(0); moov.u16(1);
                    moov.u16(0); moov.u16(0); moov.u32(0); moov.u32(0); moov.u32(0);   // reserved
                    moov.u16((uint16_t)width); moov.u16((uint16_t)height);
                    moov.u32(0x00480000); moov.u32(0x00480000); moov.u32(0);
                    moov.u16(1); for (int k = 0; k < 32; k++) moov.u8(0);
                    moov.u16(0x0018); moov.u16(0xffff);
                    { size_t r = moov.begin("avcC");
                      moov.u8(1); moov.u8(sps.size() > 1 ? sps[1] : 0x42);
                      moov.u8(sps.size() > 2 ? sps[2] : 0x00);
                      moov.u8(sps.size() > 3 ? sps[3] : 0x1f);
                      moov.u8(0xff); moov.u8(0xe1); moov.u16((int)sps.size());
                      moov.raw(sps.data(), sps.size());
                      moov.u8(1); moov.u16((int)pps.size()); moov.raw(pps.data(), pps.size());
                      moov.end(r); }
                    moov.end(q); }
                  moov.end(h); }
                { size_t h = moov.beginFull("stts"); moov.u32(1);
                  moov.u32((uint32_t)samples.size()); moov.u32(delta); moov.end(h); }
                { size_t h = moov.beginFull("stsc"); moov.u32(1);
                  moov.u32(1); moov.u32(1); moov.u32(1); moov.end(h); }
                { size_t h = moov.beginFull("stsz"); moov.u32(0);
                  moov.u32((uint32_t)samples.size());
                  for (auto& sm : samples) moov.u32((uint32_t)sm.second + 4);
                  moov.end(h); }
                { size_t h = moov.beginFull("stss"); moov.u32((uint32_t)syncSamples.size());
                  for (int idx : syncSamples) moov.u32((uint32_t)idx); moov.end(h); }
                { size_t h = moov.beginFull("stco"); moov.u32((uint32_t)samples.size());
                  size_t patch_at = moov.d.size();
                  for (size_t k = 0; k < samples.size(); k++) moov.u32(0);
                  moov.end(h);
                  // 稍后回填
                  moov.d.resize(moov.d.size());
                  // 记录位置
                  out.clear();
                  // 先算出 mdat 起始 = ftyp + moov 总长
                  size_t mdat_payload = ftyp.d.size() + moov.d.size() + 8;
                  size_t off = mdat_payload;
                  for (size_t k = 0; k < samples.size(); k++) {
                      moov.d[patch_at + k * 4 + 0] = (uint8_t)(off >> 24);
                      moov.d[patch_at + k * 4 + 1] = (uint8_t)(off >> 16);
                      moov.d[patch_at + k * 4 + 2] = (uint8_t)(off >> 8);
                      moov.d[patch_at + k * 4 + 3] = (uint8_t)off;
                      off += samples[k].second + 4;
                  }
                }
                moov.end(g); }
              moov.end(e); }
            moov.end(c); }
          moov.end(b); }
        moov.end(a);
    }

    // ---- 组装 ----
    out.clear();
    out.reserve(ftyp.d.size() + moov.d.size() + 8 + buf.size());
    out.insert(out.end(), ftyp.d.begin(), ftyp.d.end());
    out.insert(out.end(), moov.d.begin(), moov.d.end());
    Box mdat;
    { size_t a = mdat.begin("mdat");
      for (auto& sm : samples) { mdat.u32((uint32_t)sm.second); mdat.raw(buf.data() + sm.first, sm.second); }
      mdat.end(a); }
    out.insert(out.end(), mdat.d.begin(), mdat.d.end());
    return true;
}

// ============================================================================
// 导出到手机：把选中的多段录像合成一个 2×2 的 MP4，扫码即可存进相册
//   每段取 4 路 .h264 → 硬件解码 → 各缩到 960×540 →
//   拼成 1920×1080（左上=前 右上=右 左下=左 右下=后，与 App 预览一致）→
//   硬件编码 H.264（8Mbps）→ MP4（ftyp+moov+mdat，moov 前置，边下边播）
//   输出 <tmpdir>/export_<id>.mp4，10 分钟有效；同一时刻只跑一个任务
// ============================================================================
#define EXP_W 1920
#define EXP_H 1080
#define EXP_QW 960
#define EXP_QH 540
#define EXP_FPS 25
#define EXP_BITRATE 8000000
#define EXP_MAXSEG 5
#define EXP_TTL_MS (10LL * 60 * 1000)

// 槽位 0..3（左上/右上/左下/右下）各放 kNames 的哪一路
static const int kExpSlotCh[4] = {3, 1, 2, 0};

// 缩放映射：源 1280×800 → 目标 960×540。
// 直接拉满会把 16:10 压成 16:9，所以裁成 1280×720 再缩。
// 只裁上面 80 行：水印（时间 + 通道名）在最底下，裁掉就看不见了。
struct ExpMaps {
    int x[EXP_QW];
    int y[EXP_QH];
    int cx[EXP_QW / 2];
    int cy[EXP_QH / 2];
};
static const ExpMaps& expMaps() {
    static ExpMaps m = [] {
        ExpMaps t{};
        for (int i = 0; i < EXP_QW; i++) t.x[i] = i * 4 / 3;          // 1280/960
        for (int i = 0; i < EXP_QH; i++) t.y[i] = 80 + i * 4 / 3;     // 720/540，顶部裁 80 行
        for (int i = 0; i < EXP_QW / 2; i++) t.cx[i] = i * 4 / 3;
        for (int i = 0; i < EXP_QH / 2; i++) t.cy[i] = 40 + i * 4 / 3;
        return t;
    }();
    return m;
}

// ---- 单路 H.264 文件解码器：mmap 文件 + Annex-B 喂硬件解码器，逐帧出 NV12 ----
struct ExpDec {
    AMediaCodec* codec = nullptr;
    const uint8_t* base = nullptr;
    size_t size = 0;
    void* map = nullptr;
    std::vector<uint8_t> owned;      // mmap 失败时的兜底
    std::vector<NalRef> nals;
    size_t nalIdx = 0;
    size_t nalSent = 0;
    bool eosSent = false;
    bool ended = false;
    int w = CH_W, h = CH_H, stride = CH_W, sliceH = CH_H, fmt = 21;
    int cropL = 0, cropT = 0;
    ssize_t outIdx = -1;             // 还没释放的输出槽
    uint8_t* frame = nullptr;        // 当前帧（NV12/I420 平面）
    size_t frameCap = 0;
    int64_t ptsUs = 0;
    int64_t frames = 0;
    bool errored = false;
};

static void expDecClose(ExpDec& d) {
    if (d.codec != nullptr) {
        if (d.outIdx >= 0) AMediaCodec_releaseOutputBuffer(d.codec, (size_t)d.outIdx, false);
        AMediaCodec_stop(d.codec);
        AMediaCodec_delete(d.codec);
        d.codec = nullptr;
    }
    d.outIdx = -1;
    if (d.map != nullptr) { munmap(d.map, d.size); d.map = nullptr; }
    d.base = nullptr;
    d.owned.clear();
    d.owned.shrink_to_fit();
    d.nals.clear();
    d.nals.shrink_to_fit();
}

static bool expDecOpen(ExpDec& d, const std::string& path, std::string& err) {
    int fd = open(path.c_str(), O_RDONLY);
    if (fd < 0) { err = "打不开 " + path; return false; }
    struct stat fs = {};
    if (fstat(fd, &fs) != 0 || (long long)fs.st_size < 4096) {
        close(fd);
        err = "文件太小 " + path;
        return false;
    }
    d.size = (size_t)fs.st_size;
    void* m = mmap(nullptr, d.size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (m != MAP_FAILED && m != nullptr) {
        d.map = m;
        d.base = (const uint8_t*)m;
    } else {
        FILE* f = fopen(path.c_str(), "rb");
        if (f == nullptr) { err = "读不了 " + path; return false; }
        d.owned.resize(d.size);
        size_t got = fread(d.owned.data(), 1, d.owned.size(), f);
        fclose(f);
        d.owned.resize(got);
        d.base = d.owned.data();
        d.size = got;
    }
    splitAnnexB(d.base, d.size, d.nals);
    if (d.nals.empty()) { err = "没有 NAL " + path; expDecClose(d); return false; }

    std::vector<uint8_t> sps, pps;
    for (auto& r : d.nals) {
        size_t o = nalPayOff(d.base, r);
        size_t n = nalPayLen(d.base, r);
        if (r.type == 7 && sps.empty()) sps.assign(d.base + o, d.base + o + n);
        else if (r.type == 8 && pps.empty()) pps.assign(d.base + o, d.base + o + n);
        if (!sps.empty() && !pps.empty()) break;
    }
    d.codec = AMediaCodec_createDecoderByType("video/avc");
    if (d.codec == nullptr) { err = "创建解码器失败"; expDecClose(d); return false; }
    AMediaFormat* fmt = AMediaFormat_new();
    AMediaFormat_setString(fmt, AMEDIAFORMAT_KEY_MIME, "video/avc");
    AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_WIDTH, CH_W);
    AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_HEIGHT, CH_H);
    if (!sps.empty()) AMediaFormat_setBuffer(fmt, "csd-0", sps.data(), sps.size());
    if (!pps.empty()) AMediaFormat_setBuffer(fmt, "csd-1", pps.data(), pps.size());
    media_status_t st = AMediaCodec_configure(d.codec, fmt, nullptr, nullptr, 0);
    AMediaFormat_delete(fmt);
    if (st != AMEDIA_OK) { err = "配置解码器失败"; expDecClose(d); return false; }
    if (AMediaCodec_start(d.codec) != AMEDIA_OK) { err = "启动解码器失败"; expDecClose(d); return false; }
    return true;
}

// 取下一帧；false = 流结束（或出错，看 d.errored）
static bool expDecNext(ExpDec& d, int64_t* ptsOut) {
    if (d.ended || d.codec == nullptr) return false;
    if (d.outIdx >= 0) {
        AMediaCodec_releaseOutputBuffer(d.codec, (size_t)d.outIdx, false);
        d.outIdx = -1;
    }
    int64_t idleUs = 0;
    while (true) {
        // 1) 尽量把输入塞满（不阻塞），一整块 NAL 送完才推进 pts
        for (;;) {
            if (d.nalIdx >= d.nals.size()) break;
            ssize_t ii = AMediaCodec_dequeueInputBuffer(d.codec, 0);
            if (ii < 0) break;
            size_t cap = 0;
            uint8_t* in = AMediaCodec_getInputBuffer(d.codec, (size_t)ii, &cap);
            if (in == nullptr || cap == 0) { AMediaCodec_queueInputBuffer(d.codec, (size_t)ii, 0, 0, d.ptsUs, 0); break; }
            NalRef& r = d.nals[d.nalIdx];
            size_t left = r.len - d.nalSent;
            size_t n = std::min(cap, left);
            memcpy(in, d.base + r.off + d.nalSent, n);
            AMediaCodec_queueInputBuffer(d.codec, (size_t)ii, 0, n, d.ptsUs, 0);
            d.nalSent += n;
            if (d.nalSent >= r.len) { d.nalIdx++; d.nalSent = 0; d.ptsUs += 1000000 / EXP_FPS; }
        }
        if (!d.eosSent && d.nalIdx >= d.nals.size()) {
            ssize_t ii = AMediaCodec_dequeueInputBuffer(d.codec, 0);
            if (ii >= 0) {
                size_t cap = 0;
                AMediaCodec_getInputBuffer(d.codec, (size_t)ii, &cap);
                AMediaCodec_queueInputBuffer(d.codec, (size_t)ii, 0, 0, d.ptsUs,
                                             AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM);
                d.eosSent = true;
            }
        }

        // 2) 取输出
        AMediaCodecBufferInfo info{};
        ssize_t oi = AMediaCodec_dequeueOutputBuffer(d.codec, &info, 2000);
        if (oi == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
            AMediaFormat* of = AMediaCodec_getOutputFormat(d.codec);
            d.stride = fmtInt(of, AMEDIAFORMAT_KEY_STRIDE, CH_W);
            d.sliceH = fmtInt(of, AMEDIAFORMAT_KEY_SLICE_HEIGHT, CH_H);
            d.fmt = fmtInt(of, AMEDIAFORMAT_KEY_COLOR_FORMAT, 21);
            d.cropL = fmtInt(of, "crop-left", 0);
            d.cropT = fmtInt(of, "crop-top", 0);
            int cr = fmtInt(of, "crop-right", d.stride);
            int cb = fmtInt(of, "crop-bottom", d.sliceH);
            if (of) AMediaFormat_delete(of);
            if (d.stride <= 0) d.stride = CH_W;
            if (d.sliceH <= 0) d.sliceH = CH_H;
            d.w = cr - d.cropL;
            d.h = cb - d.cropT;
            if (d.w <= 0 || d.w > CH_W) d.w = CH_W;
            if (d.h <= 0 || d.h > CH_H) d.h = CH_H;
            ALOGI("dashcamd: export dec fmt=%d stride=%d slice=%d crop=%d,%d-%d,%d",
                  d.fmt, d.stride, d.sliceH, d.cropL, d.cropT, cr, cb);
            continue;
        }
        if (oi == AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED) continue;
        if (oi < 0) {
            if (d.eosSent) {
                idleUs += 2000;
                if (idleUs > 3000000) { d.ended = true; return false; }   // 3 秒没新帧就当结束
            }
            continue;
        }
        const bool eos = (info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) != 0;
        if (info.size <= 0) {
            AMediaCodec_releaseOutputBuffer(d.codec, (size_t)oi, false);
            if (eos) { d.ended = true; return false; }
            continue;
        }
        d.frame = AMediaCodec_getOutputBuffer(d.codec, (size_t)oi, &d.frameCap);
        if (d.frame == nullptr || d.frameCap == 0) {
            AMediaCodec_releaseOutputBuffer(d.codec, (size_t)oi, false);
            d.errored = true;
            d.ended = true;
            return false;
        }
        d.outIdx = oi;
        d.frames++;
        if (ptsOut != nullptr) *ptsOut = d.ptsUs;
        return true;
    }
}

// 把一整路画面（裁剪 1280×720 → 960×540）写进画布的某个格子
static void expBlit(const ExpDec& d, uint8_t* cY, uint8_t* cUV, int slot) {
    const ExpMaps& m = expMaps();
    const int qx = (slot % 2) * EXP_QW;
    const int qy = (slot / 2) * EXP_QH;
    const uint8_t* srcY = d.frame;
    const size_t ySize = (size_t)d.stride * d.sliceH;
    const bool planar = (d.fmt == 19);          // COLOR_FormatYUV420Planar
    const uint8_t* up = d.frame + ySize;
    const int uvStride = d.stride / 2;
    const uint8_t* vp = planar ? up + (size_t)uvStride * (d.sliceH / 2) : up;

    for (int y = 0; y < EXP_QH; y++) {
        const int sy = d.cropT + m.y[y];
        const uint8_t* srow = srcY + (size_t)sy * d.stride + d.cropL;
        uint8_t* drow = cY + (size_t)(qy + y) * EXP_W + qx;
        for (int x = 0; x < EXP_QW; x++) drow[x] = srow[m.x[x]];
    }
    for (int j = 0; j < EXP_QH / 2; j++) {
        const int sy = (d.cropT + m.cy[j] * 2) / 2;
        uint8_t* drow = cUV + (size_t)(qy / 2 + j) * EXP_W + qx;
        for (int i = 0; i < EXP_QW / 2; i++) {
            const int sx = (d.cropL >> 1) + m.cx[i];
            if (planar) {
                drow[i * 2 + 0] = up[(size_t)sy * uvStride + sx];
                drow[i * 2 + 1] = vp[(size_t)sy * uvStride + sx];
            } else {
                const uint8_t* s = up + (size_t)sy * d.stride + (size_t)sx * 2;
                drow[i * 2 + 0] = s[0];
                drow[i * 2 + 1] = s[1];
            }
        }
    }
}

// ---- 导出编码器：1920×1080 H.264，输出直接攒成 AVCC 采样流（落盘）----
struct ExpEnc {
    AMediaCodec* codec = nullptr;
    std::vector<uint8_t> sps, pps;
    FILE* fp = nullptr;                        // 采样载荷（AVCC，mdat 用）
    std::vector<uint32_t> sizes;
    std::vector<uint8_t> sync;
    long long payload = 0;
    int64_t frames = 0;
    bool sawEosOut = false;
    int64_t outBufs = 0;         // size>0 的输出缓冲数
    int64_t skippedNoVcl = 0;    // 没有 VCL 的缓冲（CSD/AUD 之类）
    int64_t cfgBufs = 0;
};

static bool expEncOpen(ExpEnc& e, std::string& err) {
    // 两次尝试：导出的编码器和 4 路录制抢同一个 VPU，第一次 configure 失败基本是
    // "拿不到编码器"这种瞬时状态，重建一次通常就好了。
    // 注意两次用的是**同一份参数**（导出没有需要退让的高级参数），所以这是纯重试、不是降级；
    // 以前这里的注释写成"有些编码器不认这些高级参数"，与代码不符。
    // 编码器格式的定义只在 videoenc.h 一处（录制/导出/诊断共用）。
    media_status_t lastSt = AMEDIA_ERROR_UNKNOWN;
    bool ok = false;
    for (int attempt = 0; attempt < 2 && !ok; ++attempt) {
        e.codec = AMediaCodec_createEncoderByType("video/avc");
        if (e.codec == nullptr) { err = "创建编码器失败"; return false; }
        AMediaFormat* fmt = videoenc::format(EXP_W, EXP_H, EXP_BITRATE, EXP_FPS, 1,
                                             videoenc::kFmtNv12, false);
        if (fmt != nullptr) {
            lastSt = AMediaCodec_configure(e.codec, fmt, nullptr, nullptr,
                                           AMEDIACODEC_CONFIGURE_FLAG_ENCODE);
            AMediaFormat_delete(fmt);
        }
        ok = (lastSt == AMEDIA_OK);
        if (!ok) {
            AMediaCodec_delete(e.codec);
            e.codec = nullptr;
        }
    }
    if (!ok) {
        ALOGE("dashcamd: export encoder configure failed %d", (int)lastSt);
        err = "编码器不支持 1920×1080";
        return false;
    }
    if (AMediaCodec_start(e.codec) != AMEDIA_OK) {
        AMediaCodec_delete(e.codec);
        e.codec = nullptr;
        err = "启动编码器失败";
        return false;
    }
    return true;
}

static void expEncClose(ExpEnc& e) {
    if (e.codec != nullptr) {
        AMediaCodec_stop(e.codec);
        AMediaCodec_delete(e.codec);
        e.codec = nullptr;
    }
    if (e.fp != nullptr) { fclose(e.fp); e.fp = nullptr; }
    e.sizes.clear();
    e.sync.clear();
}

static void expEncTakeCsd(ExpEnc& e) {
    AMediaFormat* of = AMediaCodec_getOutputFormat(e.codec);
    if (of == nullptr) return;
    uint8_t* p = nullptr;
    size_t n = 0;
    auto takeOne = [&](const char* key, std::vector<uint8_t>& dst) {
        if (!AMediaFormat_getBuffer(of, key, (void**)&p, &n) || p == nullptr || n < 4) return;
        // 去掉 Annex-B 起始码
        size_t skip = 0;
        if (n >= 4 && p[0] == 0 && p[1] == 0 && p[2] == 0 && p[3] == 1) skip = 4;
        else if (n >= 3 && p[0] == 0 && p[1] == 0 && p[2] == 1) skip = 3;
        dst.assign(p + skip, p + n);
    };
    if (e.sps.empty()) takeOne("csd-0", e.sps);
    if (e.pps.empty()) takeOne("csd-1", e.pps);
    AMediaFormat_delete(of);
}

// 编码器的一块输出 → 一个 AVCC 采样（去掉 SPS/PPS/AUD，只留 VCL）
static bool expEncWriteSample(ExpEnc& e, const uint8_t* buf, size_t n, bool sync) {
    std::vector<NalRef> nals;
    splitAnnexB(buf, n, nals);
    std::vector<uint8_t> au;
    for (auto& r : nals) {
        size_t o = nalPayOff(buf, r);
        size_t len = nalPayLen(buf, r);
        if (len < 1) continue;
        if (r.type == 7) {
            if (e.sps.empty()) e.sps.assign(buf + o, buf + o + len);
            continue;
        }
        if (r.type == 8) {
            if (e.pps.empty()) e.pps.assign(buf + o, buf + o + len);
            continue;
        }
        if (r.type != 1 && r.type != 5) continue;      // 只保留 VCL
        size_t at = au.size();
        au.resize(at + 4 + len);
        au[at + 0] = (uint8_t)(len >> 24);
        au[at + 1] = (uint8_t)(len >> 16);
        au[at + 2] = (uint8_t)(len >> 8);
        au[at + 3] = (uint8_t)len;
        memcpy(au.data() + at + 4, buf + o, len);
    }
    if (au.empty()) { e.skippedNoVcl++; return false; }
    if (e.fp == nullptr) return false;
    if (fwrite(au.data(), 1, au.size(), e.fp) != au.size()) return false;
    e.sizes.push_back((uint32_t)au.size());
    e.sync.push_back(sync ? 1 : 0);
    e.payload += (long long)au.size();
    return true;
}

// 把编码器里已完成的码流全部取出来；blocking=true 时等到 EOS
static bool expEncDrain(ExpEnc& e, bool blocking, std::string& err) {
    int64_t idleUs = 0;
    while (true) {
        AMediaCodecBufferInfo info{};
        ssize_t oi = AMediaCodec_dequeueOutputBuffer(e.codec, &info, blocking ? 2000 : 0);
        if (oi == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) { expEncTakeCsd(e); continue; }
        if (oi == AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED) continue;
        if (oi < 0) {
            if (!blocking) return true;
            if (e.sawEosOut) return true;
            idleUs += 2000;
            if (idleUs > 15000000) { err = "编码器超时（没等到收尾）"; return false; }
            continue;
        }
        const bool eos = (info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) != 0;
        if (info.size > 0) {
            size_t cap = 0;
            uint8_t* buf = AMediaCodec_getOutputBuffer(e.codec, (size_t)oi, &cap);
            const bool sync = (info.flags & AMEDIACODEC_BUFFER_FLAG_KEY_FRAME) != 0;
            const bool cfg = (info.flags & 2 /*CODE_CONFIG*/) != 0;
            if (cfg) e.cfgBufs++; else e.outBufs++;
            if (buf != nullptr && !cfg) {
                if (!expEncWriteSample(e, buf, (size_t)info.size, sync)) {
                    if (!e.sps.empty() && !e.pps.empty()) {
                        // 写入失败是真错（磁盘满等）
                        AMediaCodec_releaseOutputBuffer(e.codec, (size_t)oi, false);
                        err = "写临时文件失败（空间不足？）";
                        return false;
                    }
                }
            }
        }
        AMediaCodec_releaseOutputBuffer(e.codec, (size_t)oi, false);
        if (eos) { e.sawEosOut = true; if (!blocking) return true; }
    }
}

// ---- MP4 封装：ftyp + moov + mdat（moov 在 mdat 前面，边下边播）----
// 说明：结构与 h264ToMp4 的 moov 保持一致，那边是已验证的播放路径，
// 这里单独写一份，避免改动它在用的代码。
static bool expWriteMp4(const std::string& avccPath, const std::vector<uint32_t>& sizes,
                        const std::vector<uint8_t>& sync, const std::vector<uint8_t>& sps,
                        const std::vector<uint8_t>& pps, int fps,
                        const std::string& outPath, long long* outBytes, std::string& err) {
    if (sizes.empty()) { err = "没有编出任何画面"; return false; }
    if (sps.empty() || pps.empty()) { err = "编码器没有给出 SPS/PPS"; return false; }

    long long payload = 0;
    for (uint32_t s : sizes) payload += s;
    if (payload <= 0) { err = "码流为空"; return false; }
    if (payload > 3800LL * 1024 * 1024) { err = "导出文件太大（超过 3.8GB）"; return false; }

    const int width = EXP_W, height = EXP_H;
    const uint32_t timescale = 1000;
    const uint32_t delta = (uint32_t)(1000 / (fps > 0 ? fps : EXP_FPS));
    const uint32_t dur = delta * (uint32_t)sizes.size();

    size_t syncCount = 0;
    for (uint8_t s : sync) if (s) syncCount++;

    Box ftyp;
    { size_t a = ftyp.begin("ftyp"); ftyp.str("isom"); ftyp.u32(512);
      ftyp.str("isom"); ftyp.str("iso2"); ftyp.str("avc1"); ftyp.str("mp41"); ftyp.end(a); }

    Box moov;
    size_t patchAt = 0;
    {
        size_t a = moov.begin("moov");
        { size_t b = moov.beginFull("mvhd"); moov.u32(0); moov.u32(0); moov.u32(timescale); moov.u32(dur);
          moov.u32(0x00010000); moov.u16(0x0100); moov.u16(0); moov.u32(0); moov.u32(0);
          uint32_t m[9] = {0x00010000, 0, 0, 0, 0x00010000, 0, 0, 0, 0x40000000};
          for (uint32_t v : m) moov.u32(v);
          for (int k = 0; k < 6; k++) moov.u32(0);
          moov.u32(2); moov.end(b); }
        { size_t b = moov.begin("trak");
          { size_t c = moov.beginFull("tkhd", 0, 3); moov.u32(0); moov.u32(0); moov.u32(1); moov.u32(0);
            moov.u32(dur); for (int k = 0; k < 2; k++) moov.u32(0);
            moov.u16(0); moov.u16(0); moov.u16(0); moov.u16(0);
            uint32_t m[9] = {0x00010000, 0, 0, 0, 0x00010000, 0, 0, 0, 0x40000000};
            for (uint32_t v : m) moov.u32(v);
            moov.u32((uint32_t)width << 16); moov.u32((uint32_t)height << 16); moov.end(c); }
          { size_t c = moov.begin("mdia");
            { size_t e = moov.beginFull("mdhd"); moov.u32(0); moov.u32(0); moov.u32(timescale);
              moov.u32(dur); moov.u16(0x55c4); moov.u16(0); moov.end(e); }
            { size_t e = moov.beginFull("hdlr"); moov.u32(0); moov.str("vide"); moov.u32(0);
              moov.u32(0); moov.u32(0); moov.str("VideoHandler"); moov.u8(0); moov.end(e); }
            { size_t e = moov.begin("minf");
              { size_t g = moov.beginFull("vmhd", 0, 1); moov.u16(0); moov.u16(0); moov.u16(0);
                moov.u16(0); moov.end(g); }
              { size_t g = moov.begin("dinf");
                { size_t h = moov.beginFull("dref"); moov.u32(1);
                  { size_t q = moov.beginFull("url ", 0, 1); moov.end(q); }
                  moov.end(h); }
                moov.end(g); }
              { size_t g = moov.begin("stbl");
                { size_t h = moov.beginFull("stsd"); moov.u32(1);
                  { size_t q = moov.begin("avc1"); moov.u32(0); moov.u16(0); moov.u16(1);
                    moov.u16(0); moov.u16(0); moov.u32(0); moov.u32(0); moov.u32(0);
                    moov.u16((uint16_t)width); moov.u16((uint16_t)height);
                    moov.u32(0x00480000); moov.u32(0x00480000); moov.u32(0);
                    moov.u16(1); for (int k = 0; k < 32; k++) moov.u8(0);
                    moov.u16(0x0018); moov.u16(0xffff);
                    { size_t r = moov.begin("avcC");
                      moov.u8(1); moov.u8(sps.size() > 1 ? sps[1] : 0x42);
                      moov.u8(sps.size() > 2 ? sps[2] : 0x00);
                      moov.u8(sps.size() > 3 ? sps[3] : 0x1f);
                      moov.u8(0xff); moov.u8(0xe1); moov.u16((int)sps.size());
                      moov.raw(sps.data(), sps.size());
                      moov.u8(1); moov.u16((int)pps.size()); moov.raw(pps.data(), pps.size());
                      moov.end(r); }
                    moov.end(q); }
                  moov.end(h); }
                { size_t h = moov.beginFull("stts"); moov.u32(1);
                  moov.u32((uint32_t)sizes.size()); moov.u32(delta); moov.end(h); }
                { size_t h = moov.beginFull("stsc"); moov.u32(1);
                  moov.u32(1); moov.u32(1); moov.u32(1); moov.end(h); }
                { size_t h = moov.beginFull("stsz"); moov.u32(0);
                  moov.u32((uint32_t)sizes.size());
                  for (uint32_t sz : sizes) moov.u32(sz);
                  moov.end(h); }
                { size_t h = moov.beginFull("stss"); moov.u32((uint32_t)syncCount);
                  for (size_t k = 0; k < sync.size(); k++)
                      if (sync[k]) moov.u32((uint32_t)(k + 1));
                  moov.end(h); }
                { size_t h = moov.beginFull("stco"); moov.u32((uint32_t)sizes.size());
                  patchAt = moov.d.size();
                  for (size_t k = 0; k < sizes.size(); k++) moov.u32(0);
                  moov.end(h); }
                moov.end(g); }
              moov.end(e); }
            moov.end(c); }
          moov.end(b); }
        moov.end(a);
    }

    // mdat 载荷起点 = ftyp + moov + mdat 头
    size_t mdatPayload = ftyp.d.size() + moov.d.size() + 8;
    size_t off = mdatPayload;
    for (size_t k = 0; k < sizes.size(); k++) {
        moov.d[patchAt + k * 4 + 0] = (uint8_t)(off >> 24);
        moov.d[patchAt + k * 4 + 1] = (uint8_t)(off >> 16);
        moov.d[patchAt + k * 4 + 2] = (uint8_t)(off >> 8);
        moov.d[patchAt + k * 4 + 3] = (uint8_t)off;
        off += sizes[k];
    }

    FILE* in = fopen(avccPath.c_str(), "rb");
    if (in == nullptr) { err = "打不开临时码流"; return false; }
    FILE* out = fopen(outPath.c_str(), "wb");
    if (out == nullptr) { fclose(in); err = "写不了 " + outPath; return false; }

    Box mdatHead;
    { uint32_t sz = (uint32_t)(payload + 8); mdatHead.u32(sz); mdatHead.str("mdat"); }

    bool ok = true;
    auto w = [&](const void* p, size_t n) {
        if (!ok) return;
        if (fwrite(p, 1, n, out) != n) ok = false;
    };
    w(ftyp.d.data(), ftyp.d.size());
    w(moov.d.data(), moov.d.size());
    w(mdatHead.d.data(), mdatHead.d.size());
    std::vector<uint8_t> buf(1 << 20);
    long long left = payload;
    while (left > 0 && ok) {
        size_t want = (size_t)std::min<long long>((long long)buf.size(), left);
        size_t got = fread(buf.data(), 1, want, in);
        if (got != want) { ok = false; break; }
        if (fwrite(buf.data(), 1, got, out) != got) { ok = false; break; }
        left -= (long long)got;
    }
    fclose(in);
    if (fflush(out) != 0) ok = false;
    if (fclose(out) != 0) ok = false;
    if (!ok) { unlink(outPath.c_str()); err = "写 MP4 失败（空间不足？）"; return false; }
    if (outBytes != nullptr) *outBytes = (long long)(ftyp.d.size() + moov.d.size() + 8 + payload);
    ALOGI("dashcamd: export mp4 %s %lld bytes, %zu samples, moov at %zu",
          outPath.c_str(), outBytes ? *outBytes : 0LL, sizes.size(), ftyp.d.size());
    return true;
}

// ---- 任务表 ----
struct ExportJob {
    std::string id;
    std::string prefix0;
    std::string path;
    std::string err;
    std::atomic<int> state{0};        // 0=进行中 1=完成 2=失败
    std::atomic<int> progress{0};
    std::atomic<long long> bytes{0};
    std::atomic<int> durMs{0};
    int64_t doneAtMs = 0;
};
static std::mutex g_expMu;
static std::map<std::string, std::shared_ptr<ExportJob>> g_expJobs;
static std::atomic<bool> g_expBusy{false};
static std::string g_expRunningId;

static int64_t expMonoMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
}

// 临时目录：优先 /data/local/tmp，写不了再退到别处
static std::string expTmpDir() {
    static std::string cached;
    if (!cached.empty()) return cached;
    std::vector<std::string> cands = {"/data/local/tmp", "/data/vendor/dashcam", g_dir + "/.export"};
    for (auto& c : cands) {
        mkdir(c.c_str(), 0777);
        std::string probe = c + "/.wexp";
        FILE* f = fopen(probe.c_str(), "w");
        if (f != nullptr) {
            fclose(f);
            unlink(probe.c_str());
            cached = c;
            return cached;
        }
    }
    cached = "/data/local/tmp";
    return cached;
}

static std::string expUrlFor(const std::string& id) {
    return "http://" + lanIp() + ":" + std::to_string(g_httpPort.load())
           + "/export/" + id + ".mp4?k=" + g_token;
}

static std::string expStatusJson(const ExportJob& j) {
    const char* st = j.state.load() == 1 ? "done" : (j.state.load() == 2 ? "failed" : "running");
    std::string out = "{\"id\":\"" + jsonEscape(j.id) + "\",\"state\":\"" + st + "\""
            + ",\"progress\":" + std::to_string(j.progress.load())
            + ",\"bytes\":" + std::to_string(j.bytes.load())
            + ",\"dur\":" + std::to_string(j.durMs.load() / 1000)
            + ",\"name\":\"dashcam_" + jsonEscape(j.prefix0) + ".mp4\"";
    if (j.state.load() == 1) out += ",\"url\":\"" + jsonEscape(expUrlFor(j.id)) + "\"";
    if (!j.err.empty()) out += ",\"error\":\"" + jsonEscape(j.err) + "\"";
    out += "}";
    return out;
}

// 真正的合成流水线（跑在独立线程里）
static bool expBuild(const std::shared_ptr<ExportJob>& job,
                     const std::vector<std::string>& prefixes, std::string& err) {
    struct SegFiles { std::string ch[NCH]; };
    std::vector<SegFiles> segs;
    for (auto& p : prefixes) {
        SegFiles sf;
        for (int c = 0; c < NCH; c++) {
            std::string path;
            if (findSegmentH264(g_dir, p, kNames[c], path)) sf.ch[c] = path;
            else if (findSegmentH264(g_emergDir, p, kNames[c], path)) sf.ch[c] = path;
            else { err = "找不到 " + p + " 的" + kNames[c] + "录像"; return false; }
        }
        segs.push_back(sf);
    }

    const std::string tmpDir = expTmpDir();
    const std::string avccPath = tmpDir + "/export_" + job->id + ".avcc";
    const std::string outPath = tmpDir + "/export_" + job->id + ".mp4";
    unlink(avccPath.c_str());
    unlink(outPath.c_str());

    ExpEnc enc;
    if (!expEncOpen(enc, err)) return false;
    enc.fp = fopen(avccPath.c_str(), "wb");
    if (enc.fp == nullptr) { expEncClose(enc); err = "写不了临时目录 " + tmpDir; return false; }

    const int64_t expected = std::max<int64_t>(1, (int64_t)segs.size() * (g_segSec > 0 ? g_segSec : 60) * EXP_FPS);
    int64_t done = 0;
    bool ok = true;
    int64_t lastLog = expMonoMs();

    for (size_t si = 0; si < segs.size() && ok; si++) {
        ExpDec dec[4];
        for (int c = 0; c < 4; c++) {
            if (!expDecOpen(dec[c], segs[si].ch[c], err)) {
                for (int k = 0; k <= c; k++) expDecClose(dec[k]);
                ok = false;
                break;
            }
        }
        if (!ok) break;
        int64_t segFrames = 0;
        while (true) {
            bool all = true;
            for (int c = 0; c < 4; c++) {
                if (!expDecNext(dec[c], nullptr)) all = false;
            }
            if (!all) break;

            ssize_t ii = AMediaCodec_dequeueInputBuffer(enc.codec, 20000);
            if (ii < 0) { err = "编码器无响应（硬件忙）"; ok = false; break; }
            size_t cap = 0;
            uint8_t* in = AMediaCodec_getInputBuffer(enc.codec, (size_t)ii, &cap);
            const size_t need = (size_t)EXP_W * EXP_H * 3 / 2;
            if (in == nullptr || cap < need) {
                AMediaCodec_queueInputBuffer(enc.codec, (size_t)ii, 0, 0, 0, 0);
                err = "编码器输入缓冲太小";
                ok = false;
                break;
            }
            uint8_t* cY = in;
            uint8_t* cUV = in + (size_t)EXP_W * EXP_H;
            for (int slot = 0; slot < 4; slot++) expBlit(dec[kExpSlotCh[slot]], cY, cUV, slot);
            AMediaCodec_queueInputBuffer(enc.codec, (size_t)ii, 0, need,
                                         (int64_t)done * 1000000 / EXP_FPS, 0);
            done++;
            segFrames++;
            if (!expEncDrain(enc, false, err)) { ok = false; break; }

            if ((segFrames & 31) == 0) {
                int pct = (int)((done * 90) / expected);
                if (pct > 90) pct = 90;
                job->progress.store(pct);
                int64_t now = expMonoMs();
                if (now - lastLog > 10000) {
                    lastLog = now;
                    ALOGI("dashcamd: export %s seg %zu/%zu frame %lld (%d%%) enc_in=%lld enc_out=%zu",
                          job->id.c_str(), si + 1, segs.size(), (long long)done, pct,
                          (long long)done, enc.sizes.size());
                }
            }
        }
        int64_t chFrames[4] = {0, 0, 0, 0};
        for (int c = 0; c < 4; c++) {
            chFrames[c] = dec[c].frames;
            if (c == 0 || dec[c].frames != chFrames[0]) {
                // 各路帧数不一致说明录制时掉过帧：按最短的那一路截断
                ALOGI("dashcamd: export seg %zu %s frames=%lld", si, kNames[c],
                      (long long)dec[c].frames);
            }
        }
        for (int c = 0; c < 4; c++) expDecClose(dec[c]);
        if (ok) job->progress.store((int)(((int64_t)(si + 1) * 90) / (int64_t)segs.size()));
    }

    if (ok) {
        // 送 EOS，把编码器里剩下的取干净
        ssize_t ii = AMediaCodec_dequeueInputBuffer(enc.codec, 10000);
        if (ii >= 0) {
            size_t cap = 0;
            AMediaCodec_getInputBuffer(enc.codec, (size_t)ii, &cap);
            AMediaCodec_queueInputBuffer(enc.codec, (size_t)ii, 0, 0,
                                         (int64_t)done * 1000000 / EXP_FPS,
                                         AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM);
        }
        ok = expEncDrain(enc, true, err);
    }
    if (enc.fp != nullptr) { fflush(enc.fp); fclose(enc.fp); enc.fp = nullptr; }

    if (ok && enc.sizes.empty()) { err = "没编出画面（录像可能是空的）"; ok = false; }
    long long outBytes = 0;
    if (ok) {
        job->progress.store(95);
        ok = expWriteMp4(avccPath, enc.sizes, enc.sync, enc.sps, enc.pps, EXP_FPS,
                         outPath, &outBytes, err);
    }
    const int64_t totalFrames = (int64_t)enc.sizes.size();
    ALOGI("dashcamd: export enc inputs=%lld samples=%lld outbufs=%lld noVcl=%lld cfg=%lld dropped=%lld",
          (long long)done, (long long)enc.sizes.size(), (long long)enc.outBufs,
          (long long)enc.skippedNoVcl, (long long)enc.cfgBufs,
          (long long)(done - (int64_t)enc.sizes.size()));
    expEncClose(enc);
    unlink(avccPath.c_str());

    if (!ok) {
        unlink(outPath.c_str());
        return false;
    }
    job->path = outPath;
    job->bytes.store(outBytes);
    job->durMs.store((int)(totalFrames * 1000 / (EXP_FPS > 0 ? EXP_FPS : 25)));
    ALOGI("dashcamd: export %s done: %lld bytes, %lld frames, %zu segs",
          job->id.c_str(), outBytes, (long long)totalFrames, segs.size());
    return true;
}

// 不管怎么退出（包括异常），都要把录像还回去，否则会一直停在暂停状态
struct ExpHoldGuard {
    ExpHoldGuard() { g_exportHold.store(true); wakeEncodeLoop(); }
    ~ExpHoldGuard() { g_exportHold.store(false); wakeEncodeLoop(); }
};

static void expWorker(std::shared_ptr<ExportJob> job, std::vector<std::string> prefixes) {
    std::string err;
    // 导出要独占硬件编解码器：先让录像暂停（主循环会把 4 个编码器还回去），
    // 结束后 g_exportHold 清零，主循环自己开新段继续录。
    ExpHoldGuard hold;
    for (int i = 0; i < 40 && !g_effPaused.load(); i++) usleep(100 * 1000);
    usleep(200 * 1000);   // 给 closeEncoders 收尾留点时间
    ALOGI("dashcamd: export %s start (recording held: paused=%d)",
          job->id.c_str(), (int)g_effPaused.load());
    bool ok = expBuild(job, prefixes, err);
    {
        std::lock_guard<std::mutex> lk(g_expMu);
        if (ok) {
            job->state.store(1);
            job->progress.store(100);
        } else {
            job->state.store(2);
            job->err = err.empty() ? "导出失败" : err;
            ALOGE("dashcamd: export %s failed: %s", job->id.c_str(), job->err.c_str());
        }
        job->doneAtMs = expMonoMs();
        g_expBusy.store(false);
        g_expRunningId.clear();
    }
}

// 新建导出任务：成功返回 200 的 JSON；失败返回 code + JSON
static int expStart(const std::string& prefixesArg, std::string& body) {
    std::vector<std::string> prefixes;
    {
        std::string cur;
        for (char c : prefixesArg) {
            if (c == ',') { if (!cur.empty()) prefixes.push_back(cur); cur.clear(); }
            else cur.push_back(c);
        }
        if (!cur.empty()) prefixes.push_back(cur);
    }
    if (prefixes.empty()) { body = "{\"error\":\"没有指定分段\"}"; return 400; }
    if ((int)prefixes.size() > EXP_MAXSEG) {
        body = "{\"error\":\"最多 5 段\",\"max\":" + std::to_string(EXP_MAXSEG) + "}";
        return 400;
    }
    for (auto& p : prefixes) {
        bool safe = !p.empty() && p.size() <= 24;
        for (char c : p) if (!((c >= '0' && c <= '9') || c == '_')) safe = false;
        if (!safe) { body = "{\"error\":\"分段名不合法\"}"; return 400; }
    }

    bool idle = false;
    if (!g_expBusy.compare_exchange_strong(idle, true)) {
        std::string rid;
        {
            std::lock_guard<std::mutex> lk(g_expMu);
            rid = g_expRunningId;
        }
        body = "{\"error\":\"正在生成另一个视频，请稍后再试\",\"id\":\"" + jsonEscape(rid) + "\"}";
        return 409;
    }

    static std::atomic<uint32_t> seq{0};
    char idb[16];
    uint32_t v = (uint32_t)(time(nullptr) * 2654435761u) ^ (seq.fetch_add(1) + 1) * 0x9e3779b9u;
    snprintf(idb, sizeof(idb), "%08x", v);
    auto job = std::make_shared<ExportJob>();
    job->id = idb;
    job->prefix0 = prefixes.front();
    {
        std::lock_guard<std::mutex> lk(g_expMu);
        g_expRunningId = job->id;
        // 顺手清掉过期任务（正常由清理线程做，这里兜底）
        for (auto it = g_expJobs.begin(); it != g_expJobs.end();) {
            if (it->second->doneAtMs > 0 && expMonoMs() - it->second->doneAtMs > EXP_TTL_MS) {
                if (!it->second->path.empty()) unlink(it->second->path.c_str());
                it = g_expJobs.erase(it);
            } else {
                ++it;
            }
        }
        g_expJobs[job->id] = job;
    }
    std::thread([job, prefixes] {
        // 让出 CPU 给录像；导出慢一点没关系，别把录像饿死
        setpriority(PRIO_PROCESS, 0, 10);
        expWorker(job, prefixes);
    }).detach();

    body = "{\"id\":\"" + job->id + "\",\"state\":\"running\",\"progress\":0"
           ",\"url\":\"" + jsonEscape(expUrlFor(job->id)) + "\""
           ",\"name\":\"dashcam_" + jsonEscape(job->prefix0) + ".mp4\"}";
    return 200;
}

static int expLookup(const std::string& id, std::shared_ptr<ExportJob>& out) {
    std::lock_guard<std::mutex> lk(g_expMu);
    auto it = g_expJobs.find(id);
    if (it == g_expJobs.end()) return 404;
    out = it->second;
    if (out->doneAtMs > 0 && expMonoMs() - out->doneAtMs > EXP_TTL_MS) return 404;   // 过期
    return 200;
}

// 清理过期文件（10 分钟）
static void expJanitorLoop() {
    while (g_httpRun.load()) {
        sleep(20);
        std::vector<std::string> drop;
        {
            std::lock_guard<std::mutex> lk(g_expMu);
            for (auto it = g_expJobs.begin(); it != g_expJobs.end();) {
                auto& j = it->second;
                if (j->doneAtMs > 0 && expMonoMs() - j->doneAtMs > EXP_TTL_MS) {
                    if (!j->path.empty()) unlink(j->path.c_str());
                    ALOGI("dashcamd: export %s expired, cleaned", j->id.c_str());
                    it = g_expJobs.erase(it);
                } else {
                    ++it;
                }
            }
        }
    }
}

// ---- 飞书配置二维码：手机连热点后填 App ID / Secret ----
static std::string urlDecode(const std::string& in) {
    std::string out;
    for (size_t i = 0; i < in.size(); i++) {
        char c = in[i];
        if (c == '+') { out += ' '; continue; }
        if (c == '%' && i + 2 < in.size()) {
            auto hex = [](char h) -> int {
                if (h >= '0' && h <= '9') return h - '0';
                if (h >= 'a' && h <= 'f') return h - 'a' + 10;
                if (h >= 'A' && h <= 'F') return h - 'A' + 10;
                return -1;
            };
            int a = hex(in[i + 1]), b = hex(in[i + 2]);
            if (a >= 0 && b >= 0) { out += (char)((a << 4) | b); i += 2; continue; }
        }
        out += c;
    }
    return out;
}

static std::string formField(const std::string& body, const std::string& key) {
    std::string pat = key + "=";
    size_t p = 0;
    while ((p = body.find(pat, p)) != std::string::npos) {
        if (p == 0 || body[p - 1] == '&') {
            size_t b = p + pat.size();
            size_t e = body.find('&', b);
            return urlDecode(body.substr(b, e == std::string::npos ? std::string::npos : e - b));
        }
        p += pat.size();
    }
    return "";
}

static std::string jsonEsc(const std::string& s) {
    std::string o;
    for (char c : s) {
        if (c == '"' || c == '\\') { o += '\\'; o += c; }
        else if (c == '\n') o += "\\n";
        else o += c;
    }
    return o;
}

static void sendHtml(int fd, const char* status, const std::string& body) {
    char head[256];
    snprintf(head, sizeof(head),
             "HTTP/1.1 %s\r\nContent-Type: text/html; charset=utf-8\r\n"
             "Content-Length: %zu\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n",
             status, body.size());
    sendAll(fd, head, strlen(head));
    sendAll(fd, body.data(), body.size());
    close(fd);
}

static const char* kBotCfgPageHead =
    "<!doctype html><html><head><meta charset=utf-8>"
    "<meta name=viewport content='width=device-width,initial-scale=1'>"
    "<title>四路记录仪 · 飞书配置</title>"
    "<style>body{font-family:-apple-system,sans-serif;margin:16px;background:#f6f7f9}"
    "h2{font-size:18px}label{display:block;margin-top:14px;color:#333;font-size:14px}"
    "input{width:100%;box-sizing:border-box;font-size:16px;padding:10px;margin-top:6px;"
    "border:1px solid #d0d3d8;border-radius:8px;background:#fff}"
    "button{margin-top:22px;width:100%;font-size:17px;padding:12px;border:0;border-radius:10px;"
    "background:#0A84FF;color:#fff}small{color:#8a94a6;display:block;margin-top:6px}"
    ".ok{color:#177245}.err{color:#c0392b}</style></head><body>";

static void serveBotCfgGet(int fd) {
    std::string h = kBotCfgPageHead;
    h += "<h2>飞书机器人配置</h2>";
    h += "<form method=post>";
    h += "<label>App ID<small>飞书开放平台 → 凭据与基础信息，cli_ 开头</small>"
         "<input name=app_id placeholder=cli_xxxxxxxxxxxx></label>";
    h += "<label>App Secret<input name=app_secret placeholder=应用密钥></label>";
    h += "<label>允许的 open_id（可选，多个用逗号分隔）"
         "<small>只填你自己的 open_id 就只允许你使用</small>"
         "<input name=open_ids placeholder=ou_xxxx,ou_yyyy></label>";
    h += "<button type=submit>保存并启动</button>";
    h += "</form><small>提交后机器人会自动重启，配置保存在车机本地。</small></body></html>";
    sendHtml(fd, "200 OK", h);
}

static void serveBotCfgPost(int fd, const std::string& body) {
    std::string appId = formField(body, "app_id");
    std::string secret = formField(body, "app_secret");
    std::string openIds = formField(body, "open_ids");
    std::string err;
    if (appId.rfind("cli_", 0) != 0 || appId.size() < 12) err = "App ID 应该以 cli_ 开头";
    else if (secret.size() < 16) err = "App Secret 太短（请完整复制）";

    std::string h = kBotCfgPageHead;
    if (!err.empty()) {
        h += "<h2 class=err>保存失败</h2><p>" + err + "</p>";
        h += "<p><a href=\"javascript:history.back()\">返回修改</a></p></body></html>";
        sendHtml(fd, "200 OK", h);
        return;
    }

    // open_ids → JSON 数组
    std::string idsJson;
    {
        std::string cur;
        for (size_t i = 0; i <= openIds.size(); i++) {
            char c = (i < openIds.size()) ? openIds[i] : ',';
            if (c == ',' || c == ' ' || c == ';' || c == '\n') {
                if (!cur.empty()) {
                    if (!idsJson.empty()) idsJson += ", ";
                    idsJson += "\"" + jsonEsc(cur) + "\"";
                    cur.clear();
                }
            } else {
                cur += c;
            }
        }
    }

    std::string json = "{\n";
    json += "  \"app_id\": \"" + jsonEsc(appId) + "\",\n";
    json += "  \"app_secret\": \"" + jsonEsc(secret) + "\",\n";
    json += "  \"allowed_open_ids\": [" + idsJson + "],\n";
    json += "  \"dashcam_addr\": \"http://127.0.0.1:8765\",\n";
    json += "  \"token_file\": \"/data/local/tmp/dashcam.token\",\n";
    json += "  \"log_file\": \"/data/local/tmp/feishu-bot/bot.log\",\n";
    json += "  \"max_file_mb\": 30,\n";
    json += "  \"dns\": \"\",\n";
    json += "  \"push_interval_min\": 30,\n";
    json += "  \"alerts_enabled\": true,\n";
    json += "  \"push_to\": \"\"\n";
    json += "}\n";

    std::string dir = std::string(kBotDir);
    runCmd(("mkdir -p " + dir).c_str());
    std::string path = dir + "/bot.json";
    bool ok = false;
    FILE* f = fopen(path.c_str(), "w");
    if (f != nullptr) {
        fwrite(json.data(), 1, json.size(), f);
        fclose(f);
        chmod(path.c_str(), 0600);
        ok = true;
    }
    if (ok) {
        ALOGI("dashcamd: 网页写入飞书配置 app_id=%s open_ids=%zu", appId.c_str(), idsJson.size());
        ctl().stop("feishu-bot");
        runCmd("pkill -f feishu-bot 2>/dev/null");
        usleep(500 * 1000);
        ALOGI("dashcamd: bot_start -> %s", handleCtl("bot_start").c_str());
    }
    h += ok ? "<h2 class=ok>已保存</h2><p>机器人正在重启，稍后可在飞书里发「状态」验证。</p>"
            : "<h2 class=err>写入失败</h2><p>车机上无法写配置目录。</p>";
    h += "</body></html>";
    sendHtml(fd, "200 OK", h);
}

// ---- 日志打包：手机扫码下载（车机热点下） ----
static std::string runBounded(const char* cmd, size_t maxBytes) {
    std::string out;
    FILE* f = popen(cmd, "r");
    if (f == nullptr) return out;
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
        out.append(buf, n);
        if (out.size() >= maxBytes) break;
    }
    pclose(f);
    if (out.size() > maxBytes) out.resize(maxBytes);
    return out;
}

static std::string buildLogBundle() {
    struct tm tmv;
    time_t now = time(nullptr);
    localtime_r(&now, &tmv);
    char ts[32];
    strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &tmv);

    std::string s;
    s += "===== dashcam 日志包 ", s += ts, s += " =====\n";
    s += "ver="; s += "?"; s += "\n\n";

    s += "----- /status -----\n";
    s += statusText();
    s += "\n----- logcat（我们的 tag，最近 300 行）-----\n";
    s += runBounded("logcat -d -t 300 -s dashcamd:V evs_proxy_standalone:V "
                    "DashCamSettings:V DashCamMain:V DashCamInstall:V DashCamBlind:V 2>&1", 512 * 1024);
    // logcat 在 daemon 域里执行不了（SELinux）：再带一份我们自己写的日志文件
    s += "\n----- dashcamd.log（自带日志，最近 300 行，含上一次滚动）-----\n";
    s += runBounded("tail -n 300 /data/local/tmp/dashcamd.log 2>&1", 256 * 1024);
    s += runBounded("tail -n 120 /data/local/tmp/dashcamd.log.1 2>/dev/null | tail -40", 64 * 1024);
    s += "\n----- settings_app.conf -----\n";
    s += runBounded("cat /data/media/0/Android/data/com.dashcam.viewer/files/settings_app.conf 2>&1", 8192);
    s += "\n----- 进程 -----\n";
    s += runBounded("ps -A -o PID,NAME 2>/dev/null | grep -E 'dashcamd|evs_proxy|evsrenderengine|evsapp' 2>&1", 8192);
    s += "\n----- /vendor 组件 -----\n";
    s += runBounded("ls -l /vendor/bin/dashcamd /vendor/bin/evs_proxy_standalone "
                    "/vendor/lib64/libevsproxy_preload.so 2>&1; "
                    "ls -l /vendor/etc/init/ 2>/dev/null | grep -E 'evs|dashcam' 2>&1", 16384);
    s += "\n----- 存储 -----\n";
    s += runBounded("df -h /data /vendor 2>&1 | head -6", 8192);
    return s;
}

static void serveLog(int fd) {
    std::string body = buildLogBundle();
    struct tm tmv;
    time_t now = time(nullptr);
    localtime_r(&now, &tmv);
    char name[64];
    strftime(name, sizeof(name), "dashcam_log_%Y%m%d_%H%M%S.txt", &tmv);
    char disp[128];
    snprintf(disp, sizeof(disp), "attachment; filename=\"%s\"", name);
    char head[320];
    snprintf(head, sizeof(head),
             "HTTP/1.1 200 OK\r\nContent-Type: text/plain; charset=utf-8\r\n"
             "Content-Length: %zu\r\nContent-Disposition: %s\r\n"
             "Cache-Control: no-store\r\nConnection: close\r\n\r\n",
             body.size(), disp);
    sendAll(fd, head, strlen(head));
    sendAll(fd, body.data(), body.size());
    close(fd);
}

// ---- HTTP 路由：/export（新建任务 / 查进度 / 下 MP4）----
static bool expRoute(int fd, const std::string& path, const std::string& range) {
    if (path.rfind("/export", 0) != 0) return false;
    const std::string sub = path.substr(7);

    auto sendJson = [&](const char* status, const std::string& body) {
        char head[256];
        snprintf(head, sizeof(head),
                 "HTTP/1.1 %s\r\nContent-Type: application/json; charset=utf-8\r\n"
                 "Content-Length: %zu\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n",
                 status, body.size());
        sendAll(fd, head, strlen(head));
        sendAll(fd, body.data(), body.size());
        close(fd);
    };

    if (sub.empty() || sub[0] != '/') {
        // /export?prefixes=a,b,c  → 新建任务
        std::string q = path.find('?') == std::string::npos ? "" : path.substr(path.find('?') + 1);
        std::string prefixes;
        size_t pm = q.find("prefixes=");
        if (pm != std::string::npos) {
            prefixes = q.substr(pm + 9);
            size_t amp = prefixes.find('&');
            if (amp != std::string::npos) prefixes = prefixes.substr(0, amp);
        }
        std::string body;
        int code = expStart(prefixes, body);
        if (code == 200) sendJson("200 OK", body);
        else if (code == 409) sendJson("409 Conflict", body);
        else if (code == 503) sendJson("503 Service Unavailable", body);
        else sendJson("400 Bad Request", body);
        return true;
    }

    std::string id = sub.substr(1);
    size_t qm = id.find('?');
    if (qm != std::string::npos) id = id.substr(0, qm);
    bool wantFile = (id.size() > 4 && id.compare(id.size() - 4, 4, ".mp4") == 0);
    if (wantFile) id = id.substr(0, id.size() - 4);
    bool idOk = !id.empty() && id.size() <= 16;
    for (char c : id) if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) idOk = false;
    if (!idOk) { sendJson("404 Not Found", "{\"error\":\"没有这个导出任务\"}"); return true; }

    std::shared_ptr<ExportJob> job;
    if (expLookup(id, job) != 200 || !job) {
        sendJson("404 Not Found", "{\"error\":\"已过期或不存在\"}");
        return true;
    }
    if (!wantFile) { sendJson("200 OK", expStatusJson(*job)); return true; }
    if (job->state.load() != 1 || job->path.empty()) {
        sendJson("202 Accepted", expStatusJson(*job));
        return true;
    }
    std::string disp = "attachment; filename=\"dashcam_" + job->prefix0 + ".mp4\"";
    serveFile(fd, job->path, range, "video/mp4", disp.c_str());
    close(fd);
    return true;
}

// 把"有效转向侧位"推给引擎的 BlindShare（引擎据此决定发不发、发哪一路）。
// 引擎侧 2 秒收不到就自动当作无转向。
// 录制健康看门狗：fps 掉到 20 以下时打印 fps/写入速率/队列深度，便于定位是 U 盘慢还是编码器卡
static std::atomic<int64_t> g_openSegStartNs{0};   // 进入 openSegment 的时刻（卡死检测用）
static std::atomic<int> g_openSegStage{0};         // 0=空闲 1=建编码器 2=完成
static void codecWatchdog() {
    setThreadName("codecwd");
    while (g_running.load()) {
        usleep(2 * 1000 * 1000);
        if (g_openSegStage.load() != 1) continue;
        int64_t t0 = g_openSegStartNs.load();
        int64_t ms = (monoNs() - t0) / 1000000;
        if (ms > 8000) {
            static int64_t lastWarn = 0;
            if (monoNs() - lastWarn > 10000000000LL) {
                lastWarn = monoNs();
                ALOGE("dashcamd: 编码器创建卡住 %lldms（media.codec 可能卡死，录像是停的）",
                      (long long)ms);
            }
        }
    }
}

static void healthTick() {
    static int64_t lastNs = monoNs();
    static uint64_t lastWr = 0;

        int64_t now = monoNs();
        double sec = (now - lastNs) / 1e9;
        lastNs = now;
        uint64_t wr = 0;
        FILE* f = fopen("/proc/self/io", "r");
        if (f != nullptr) {
            char line[256];
            while (fgets(line, sizeof(line), f) != nullptr) {
                if (strncmp(line, "write_bytes:", 12) == 0) {
                    wr = strtoull(line + 12, nullptr, 10);
                    break;
                }
            }
            fclose(f);
        }
        double wrMb = (wr >= lastWr && sec > 0) ? (double)(wr - lastWr) / sec / 1048576.0 : 0.0;
        lastWr = wr;
        static uint64_t lastFrames = 0;
        static int64_t lastFpsNs = 0;
        uint64_t fr = g_totalFrames.load();
        int fps = 0;
        if (lastFpsNs != 0 && now > lastFpsNs) {
            fps = (int)((fr - lastFrames) * 1000000000LL / (now - lastFpsNs));
        }
        lastFrames = fr;
        lastFpsNs = now;
        // 没画面（待机/相机被 360 占用）：只记日志，不重启相机 —— 重启会把厂商 360 一起打断
        {
            static int64_t lastNoFrameLog = 0;
            const int64_t idle = now - g_lastFrameNs.load();
            if (idle > 15LL * 1000000000LL && now - lastNoFrameLog > 60LL * 1000000000LL) {
                lastNoFrameLog = now;
                ALOGW("dashcamd: no frames for %llds (idle, keep waiting)",
                      (long long)(idle / 1000000000LL));
            }
        }
        if (fps < 20) {
            size_t q = 0;
            { std::lock_guard<std::mutex> lk(g_qmutex); q = g_queue.size(); }
            ALOGW("dashcamd: low fps %d, write %.2f MB/s, queue=%zu, drops=%llu",
                  fps, wrMb, q, (unsigned long long)g_dropped.load());
        }
    }


static void blindCtlLoop() {
    setThreadName("blindCtl");
    int fd = -1;
    int lastSent = -1;
    int lastSide = 0;
    int64_t lastSideNs = 0;
    int64_t lastSendNs = 0;
    while (g_running.load()) {
        if (fd < 0) {
            fd = socket(AF_UNIX, SOCK_STREAM, 0);
            if (fd < 0) {
                usleep(1000 * 1000);
                continue;
            }
            struct sockaddr_un addr {};
            addr.sun_family = AF_UNIX;
            addr.sun_path[0] = 0;
            const char* name = "dashcam_blind_ctl";
            memcpy(addr.sun_path + 1, name, strlen(name));
            const socklen_t len =
                    (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + strlen(name));
            if (connect(fd, (struct sockaddr*)&addr, len) != 0) {
                close(fd);
                fd = -1;
                usleep(1000 * 1000);
                continue;
            }
            ALOGI("dashcamd: blind ctl connected (engine BlindShare)");
            lastSent = -1;   // 重连后重发一次
        }
        int64_t now = monoNs();
        int sim = g_blindSimSide.load();
        if (sim >= 0 && now - g_blindSimSetNs.load() > 600000000000LL) {   // 10 分钟
            g_blindSimSide.store(-1);
            sim = -1;
            ALOGW("dashcamd: blind sim side expired -> follow turn signal");
        }
        if (sim >= 0) {
            uint8_t b = (uint8_t)sim;
            if (sim != lastSent || now - lastSendNs > 1000000000LL) {   // 变化 + 1 秒保活
                if (send(fd, &b, 1, MSG_NOSIGNAL) != 1) {
                    close(fd);
                    fd = -1;
                    continue;
                }
                lastSent = sim;
                lastSendNs = now;
            }
            usleep(100 * 1000);
            continue;
        }
        int side = g_turnSide.load();
        int eff = 0;
        (void)now;
        if (g_forceDual.load() != 0 || g_reverse.load() != 0) {
            eff = 3;
        } else if (side != 0) {
            eff = side;
            lastSide = side;
            lastSideNs = now;
        } else if (lastSide != 0 && now - lastSideNs < (int64_t)g_blindHoldMs.load() * 1000000LL) {
            eff = lastSide;
        }
        if (eff != lastSent || now - lastSendNs > 1000000000LL) {
            uint8_t b = (uint8_t)eff;
            ssize_t n = send(fd, &b, 1, MSG_NOSIGNAL);
            if (n != 1) {
                close(fd);
                fd = -1;
                ALOGW("dashcamd: blind ctl send failed, reconnect");
                continue;
            }
            lastSent = eff;
            lastSendNs = now;
        }
        usleep(100 * 1000);
    }
    if (fd >= 0) close(fd);
}

// App 请求格式化 U 盘：format.req -> sm format <volume-id> -> format.result
static void handleFormatRequest() {
    std::string appDir = "/data/media/0/Android/data/com.dashcam.viewer/files";
    std::string req = appDir + "/format.req";
    if (access(req.c_str(), F_OK) != 0) return;
    {   // 幂等：同一份请求只处理一次
        static long long lastSig = -1;
        struct stat st{};
        long long sig = (stat(req.c_str(), &st) == 0) ? (long long)st.st_mtime * 1000 + (long long)st.st_size : -1;
        if (sig == lastSig) return;
        lastSig = sig;
    }
    // 内容为 check 时只解析卷、不真格式化（用于自检/调试）
    bool dryRun = false;
    {
        FILE* rf = fopen(req.c_str(), "r");
        if (rf != nullptr) {
            char buf[32] = {0};
            if (fgets(buf, sizeof(buf), rf) != nullptr && strncmp(buf, "check", 5) == 0) dryRun = true;
            fclose(rf);
        }
    }
    unlink(req.c_str());

    std::string mount = findUsbMount();
    std::string result = "error: 未检测到 U 盘";
    if (mount.empty()) {
        // 盘插着但挂不上（exFAT/NTFS）：用 /sys/block 里的 removable 盘推出卷 id，
        // 再让 vold 格成 vfat —— 这正是"车机不认这个盘"时唯一能自救的路。
        RawUsb raw = findRawUsb();
        if (raw.found && !raw.volId.empty()) {
            ALOGI("dashcamd: format unmounted usb %s fs=%s volId=%s",
                  raw.dev.c_str(), raw.fs.c_str(), raw.volId.c_str());
            if (dryRun) {
                result = "ok: 就绪 " + raw.volId + " (未挂载 " + raw.fs + ")";
                ALOGI("dashcamd: format dry-run (unmounted), %s", result.c_str());
                mount.clear();
                goto format_done;
            }
            closeEncoders();
            sleep(1);
            std::string out = runCmd(("export PATH=/system/bin:/system/xbin; unset LD_PRELOAD; "
                                      "sm format " + raw.volId + " 2>&1").c_str());
            ALOGI("dashcamd: sm format(%s) -> %s", raw.volId.c_str(), out.c_str());
            runCmd(("export PATH=/system/bin:/system/xbin; unset LD_PRELOAD; "
                    "/system/bin/sm mount " + raw.volId + " 2>&1").c_str());
            sleep(2);
            result = (out.find("Error") != std::string::npos || out.find("error") != std::string::npos)
                             ? ("error: " + out) : "ok";
        }
    }
format_done:
    if (!mount.empty()) {
        std::string uuid = mount.substr(mount.find_last_of('/') + 1);
        std::string list = runCmd("export PATH=/system/bin:/system/xbin; unset LD_PRELOAD; sm list-volumes all 2>&1");
        ALOGI("dashcamd: sm list-volumes output: [%s]", list.c_str());
        std::string id;
        size_t pos = 0;
        while (pos < list.size()) {
            size_t eol = list.find('\n', pos);
            std::string line = list.substr(pos, eol == std::string::npos ? std::string::npos : eol - pos);
            if (line.find(uuid) != std::string::npos && line.find("public:") == 0) {
                id = line.substr(0, line.find(' '));
                break;
            }
            if (eol == std::string::npos) break;
            pos = eol + 1;
        }
        if (id.empty()) {
            result = "error: 找不到卷 " + uuid;
        } else if (dryRun) {
            result = "ok: 就绪 " + id + " (" + uuid + ")";
            ALOGI("dashcamd: format dry-run, volume %s", id.c_str());
        } else {
            // 关键：先关闭所有录像文件，否则 vold 卸载时会把本进程 kill 掉
            ALOGI("dashcamd: closing files before format");
            closeEncoders();
            sleep(1);
            ALOGI("dashcamd: formatting usb volume %s (%s)", id.c_str(), uuid.c_str());
            std::string cmd = "export PATH=/system/bin:/system/xbin; unset LD_PRELOAD; sm format " + id + " 2>&1";
            std::string out = runCmd(cmd.c_str());
            ALOGI("dashcamd: sm format output: %s", out.c_str());
            // 格式化后卷会变成 unmounted，主动挂回来
            runCmd(("export PATH=/system/bin:/system/xbin; unset LD_PRELOAD; "
                    "/system/bin/sm mount " + id + " 2>&1").c_str());
            sleep(2);
            result = out.find("Error") != std::string::npos || out.find("error") != std::string::npos
                             ? ("error: " + out)
                             : "ok";
        }
    }

    // 格式化后卷名可能变了，重新解析并恢复录制
    if (result == "ok") {
        sleep(2);
        bool fellBack = false;
        std::string d = resolveDir(g_storagePref, &fellBack);
        g_dir = d;
        g_emergDir = emergDirFor(g_dir);
        ALOGI("dashcamd: after format, recording to %s", g_dir.c_str());
        openSegment();
    }

    // 结果写回 App 目录；该目录写不进去时（SELinux）再写一份到录制目录
    std::vector<std::string> resCands = {appDir + "/format.result", g_dir + "/format.result"};
    for (const auto& resPath : resCands) {
        FILE* f = fopen(resPath.c_str(), "w");
        if (f != nullptr) {
            fprintf(f, "%s\n", result.c_str());
            fclose(f);
            chmod(resPath.c_str(), 0666);
            ALOGI("dashcamd: format result written to %s", resPath.c_str());
            break;
        }
    }
    ALOGI("dashcamd: format result: %s", result.c_str());
}


// 保护最近 N 段（含当前段）：碰撞时把碰撞前的若干段一起锁住
static void protectRecentSegments(int count, const char* reason) {
    if (count <= 0) return;
    std::vector<std::string> prefixes;
    if (DIR* d = opendir(g_dir.c_str())) {
        struct dirent* e;
        while ((e = readdir(d)) != nullptr) {
            std::string name = e->d_name;
            if (name.size() < 20 || !isVideoName(name)) continue;
            std::string prefix = name.substr(0, 15);
            // 只认 20261114_193905 这种
            if (prefix.size() != 15 || prefix[8] != '_') continue;
            if (std::find(prefixes.begin(), prefixes.end(), prefix) == prefixes.end()) {
                prefixes.push_back(prefix);
            }
        }
        closedir(d);
    }
    std::sort(prefixes.begin(), prefixes.end());   // 时间戳字典序即时间序

    int marked = 0;
    int start = std::max(0, (int)prefixes.size() - count);
    for (int i = start; i < (int)prefixes.size(); i++) {
        if (prefixes[i] == g_curPrefix) {
            markEvent(prefixes[i], reason);     // 当前段稍后切段时搬走
        } else {
            markEvent(prefixes[i], reason);
        }
        marked++;
    }
    if (g_curPrefix.empty()) marked += 0;
    ALOGI("dashcamd: protect recent %d segments (marked %d, reason=%s)", count, marked, reason);
}

static void markEvent(const std::string& prefix, const char* reason) {
    if (prefix.empty()) return;

    bool emergency = (strstr(reason, "impact") != nullptr) || (strstr(reason, "manual") != nullptr);
    // 关掉"启用紧急录像"时：手动标记的分段**不搬进紧急目录**，
    // 只打 .event 标记留在普通目录里 —— 普通目录的清理会跳过带标记的分段，
    // 所以它不会被自动删；空间不足时淘汰的是最早的普通录像。
    if (emergency && g_eventEnabled.load()) g_emergencySegs.insert(prefix);

    std::string path = g_dir + "/" + prefix + ".event";
    if (access(path.c_str(), F_OK) != 0) {
        FILE* f = fopen(path.c_str(), "w");
        if (f != nullptr) {
            fprintf(f, "%ld %s\n", (long)time(NULL), reason);
            fclose(f);
            chmod(path.c_str(), 0666);
            ALOGI("dashcamd: EVENT marked %s (%s)", prefix.c_str(), reason);
        }
    }
    // 已结束的分段：连标记一起搬到紧急目录
    if (emergency && prefix != g_curPrefix) moveSegmentToEmergency(prefix);
}

// 找 U 盘挂载点（Android 上外接存储挂到 /mnt/media_rw/<UUID>）
// 取某个挂载点的挂载选项
static std::string mountOptions(const std::string& mnt) {
    FILE* f = fopen("/proc/mounts", "r");
    if (f == nullptr) return "";
    char line[512];
    std::string opts;
    while (fgets(line, sizeof(line), f) != nullptr) {
        char dev[256], m[256], type[64], o[256];
        if (sscanf(line, "%255s %255s %63s %255s", dev, m, type, o) != 4) continue;
        if (mnt == m) {
            opts = o;
            break;
        }
    }
    fclose(f);
    return opts;
}

// ---------------- U 盘挂载探测 ----------------
// 老版本只认 4 个前缀 + 9 种文件系统，ROM 一换就瞎。这里改成：
//   1) 解析 /proc/self/mountinfo（比 /proc/mounts 多 major:minor，能查 removable）
//   2) 排除虚拟文件系统、emulated、以及内部卷（/mnt/vendor、/mnt/expand 等）
//   3) 按"可移动 + 路径形态"打分，取最高分的可写候选
//   4) 探测结果缓存 30 秒（心跳每 2 秒问一次，以前等于每 2 秒往 U 盘根目录写一个探针）

struct MountCand {
    std::string path;
    std::string type;
    bool removable = false;
    int score = 0;
};

static std::string unescapeMount(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); i++) {
        if (in[i] == '\\' && i + 3 < in.size() && in[i + 1] >= '0' && in[i + 1] <= '7') {
            int v = (in[i + 1] - '0') * 64 + (in[i + 2] - '0') * 8 + (in[i + 3] - '0');
            out.push_back((char)v);
            i += 3;
        } else {
            out.push_back(in[i]);
        }
    }
    return out;
}

// 这些是虚拟/内部文件系统，绝不可能是 U 盘
static bool virtualFs(const char* t) {
    static const char* bad[] = {"tmpfs", "devpts", "proc", "sysfs", "cgroup", "cgroup2", "selinuxfs",
                                "debugfs", "tracefs", "bpf", "configfs", "functionfs", "pstore",
                                "binfmt_misc", "securityfs", "efivarfs", "mqueue", "hugetlbfs",
                                "autofs", "overlay", "squashfs", "ramfs", "rootfs", "nsfs",
                                "devtmpfs", "adb", "mtp", "ptp", "erofs", "incfs", "portal"};
    for (const char* b : bad) {
        if (strcmp(t, b) == 0) return true;
    }
    return false;
}

// 可能是可移动介质的文件系统（NTFS/exFAT 各家写法都算上）
static bool mediaFs(const char* t) {
    if (strncmp(t, "fuse", 4) == 0) return true;   // fuse / fuse.exfat / fuse.ntfs / fuseblk
    static const char* ok[] = {"vfat", "msdos", "exfat", "texfat", "tntfs", "ntfs", "ntfs3",
                               "sdfat", "esdfs", "sdcardfs", "iso9660", "udf", "ums"};
    for (const char* o : ok) {
        if (strcmp(t, o) == 0) return true;
    }
    return false;
}

static bool readRemovable(const char* majmin) {
    if (majmin == nullptr || majmin[0] == 0) return false;
    char path[160];
    for (int pass = 0; pass < 2; pass++) {
        snprintf(path, sizeof(path), "/sys/dev/block/%s/%sremovable", majmin, pass == 0 ? "" : "../");
        FILE* f = fopen(path, "r");
        if (f == nullptr) continue;
        int v = 0;
        if (fscanf(f, "%d", &v) != 1) v = 0;
        fclose(f);
        return v == 1;
    }
    return false;
}

static std::vector<MountCand> collectMounts() {
    std::vector<MountCand> out;
    FILE* f = fopen("/proc/self/mountinfo", "r");
    if (f == nullptr) f = fopen("/proc/mounts", "r");
    if (f == nullptr) return out;
    char line[2048];
    while (fgets(line, sizeof(line), f) != nullptr) {
        const bool mountinfo = (strstr(line, " - ") != nullptr);
        char majmin[64] = {0}, mnt[512] = {0}, opts[256] = {0}, type[64] = {0}, src[512] = {0};
        if (mountinfo) {
            char* sep = strstr(line, " - ");
            if (sscanf(line, "%*d %*d %63s %*s %511s %255s", majmin, mnt, opts) < 3) continue;
            if (sscanf(sep + 3, "%63s %511s", type, src) < 2) continue;
        } else {
            // /proc/mounts: dev mnt type opts 0 0
            if (sscanf(line, "%511s %511s %63s %255s", src, mnt, type, opts) < 4) continue;
        }
        std::string path = unescapeMount(mnt);
        if (path == "/" || path.empty()) continue;
        if (path.find("emulated") != std::string::npos) continue;
        if (path.find("/self") != std::string::npos) continue;
        // 应用命名空间/内部卷：不是 U 盘
        static const char* skipPrefix[] = {"/mnt/runtime", "/mnt/pass_through", "/mnt/installer",
                                           "/mnt/androidwritable", "/mnt/expand", "/mnt/vendor",
                                           "/mnt/product", "/mnt/system", "/proc", "/sys", "/dev"};
        bool skip = false;
        for (const char* sp : skipPrefix) {
            if (path.rfind(sp, 0) == 0) { skip = true; break; }
        }
        if (skip) continue;
        if (virtualFs(type)) continue;
        bool managed = (path.rfind("/storage/", 0) == 0) || (path.rfind("/mnt/", 0) == 0);
        bool removable = readRemovable(majmin);
        // 路径在 /storage 或 /mnt 下、且文件系统像可移动介质；或者块设备本身就是可移动的
        if (!(managed && mediaFs(type)) && !removable) continue;

        MountCand c;
        c.path = path;
        c.type = type;
        c.removable = removable;
        c.score = 0;
        if (removable) c.score += 100;
        if (path.rfind("/mnt/media_rw/", 0) == 0) c.score += 60;   // 裸块设备，没有 FUSE 开销，优先
        else if (path.rfind("/storage/", 0) == 0) c.score += 50;   // vold 的 FUSE 挂载点
        else if (path.rfind("/mnt/user/", 0) == 0) c.score += 30;  // FUSE 的实际挂载点
        else c.score += 5;
        if (strstr(opts, "ro,") != nullptr || strcmp(opts, "ro") == 0) c.score -= 30;
        out.push_back(c);
    }
    fclose(f);
    std::sort(out.begin(), out.end(),
              [](const MountCand& a, const MountCand& b) { return a.score > b.score; });
    // 同一个卷可能同时有 /mnt/media_rw/X 和 /storage/X，各留一个即可
    std::vector<MountCand> uniq;
    for (const auto& c : out) {
        bool dup = false;
        for (const auto& u : uniq) {
            if (u.path == c.path) { dup = true; break; }
        }
        if (!dup) uniq.push_back(c);
    }
    return uniq;
}

// 探测缓存：心跳 2 秒问一次，不能每次都往卷根目录写 .wtest
struct ProbeEntry {
    bool ok = false;
    int64_t ts = 0;
    std::string why;
};
static std::mutex g_probeMu;
static std::map<std::string, ProbeEntry> g_probeCache;

static bool mountWritableCached(const std::string& mnt, std::string* why) {
    const int64_t now = monoNs();
    {
        std::lock_guard<std::mutex> lk(g_probeMu);
        auto it = g_probeCache.find(mnt);
        if (it != g_probeCache.end() && now - it->second.ts < 30LL * 1000000000LL) {
            if (why) *why = it->second.why;
            return it->second.ok;
        }
    }
    std::string reason;
    bool ok = dirWritable(mnt, &reason);
    {
        std::lock_guard<std::mutex> lk(g_probeMu);
        ProbeEntry e;
        e.ok = ok;
        e.ts = now;
        e.why = reason;
        g_probeCache[mnt] = e;
    }
    if (why) *why = reason;
    return ok;
}

// /status 里的 mounts=：给远程诊断用，列出得分最高的几个候选（不做写探测）
static std::string statusMountSummary() {
    std::vector<MountCand> cands = collectMounts();
    std::string out;
    int n = 0;
    for (const auto& c : cands) {
        if (n++ >= 3) break;
        if (!out.empty()) out += " ";
        out += c.path + "(" + c.type + (c.removable ? ",rm" : "") + ")";
    }
    return out.empty() ? "-" : out;
}

static std::string findUsbMount() {
    std::vector<MountCand> cands = collectMounts();
    if (cands.empty()) return "";
    std::string first;
    for (size_t i = 0; i < cands.size() && i < 3; i++) {
        if (mountWritableCached(cands[i].path, nullptr)) return cands[i].path;
        if (first.empty()) first = cands[i].path;
    }
    // 都不太可写：返回最高分那个，让 resolveDir 去报具体原因（usbfail）
    return first;
}

static bool dirWritable(const std::string& dir, std::string* why) {
    if (dir.empty()) {
        if (why) *why = "no mount";
        return false;
    }
    mkdir(dir.c_str(), 0777);
    chmod(dir.c_str(), 0777);
    std::string probe = dir + "/.wtest";
    FILE* f = fopen(probe.c_str(), "w");
    if (f == nullptr) {
        if (why) {
            *why = dir + " errno=" + std::to_string(errno) + " " + strerror(errno);
        }
        return false;
    }
    fclose(f);
    unlink(probe.c_str());
    return true;
}

// 根据偏好解析实际录制目录；U 盘不可用时自动回落到内置存储
static std::string resolveDir(const std::string& pref, bool* fellBack) {
    if (fellBack) *fellBack = false;
    if (pref != "usb") return g_internalDir;

    std::string mount = findUsbMount();
    if (!mount.empty()) {
        std::string dir = mount + "/DashCam";
        std::string why;
        if (dirWritable(dir, &why)) {
            g_usbFail.clear();
            return dir;
        }
        // 只读挂载再试一次：remount rw
        std::string opts = mountOptions(mount);
        if (opts.find("ro,") != std::string::npos || opts.rfind("ro", 0) == 0) {
            ALOGW("dashcamd: usb mount is ro (%s), trying remount rw", mount.c_str());
            std::string cmd = "mount -o remount,rw " + mount + " 2>&1";
            (void)system(cmd.c_str());
            if (dirWritable(dir, &why)) {
                g_usbFail.clear();
                return dir;
            }
        }
        g_usbFail = "mount=" + mount + " " + why;
        ALOGE("dashcamd: usb not writable: %s -> fallback internal", g_usbFail.c_str());
    } else {
        // 没挂上：看看是不是插了盘但文件系统不认识（车机只有 vfat）
        RawUsb raw = findRawUsb();
        if (raw.found && !raw.fs.empty()) {
            g_usbFail = "inserted but not mounted (fs=" + raw.fs + ")";
        } else {
            g_usbFail = "no removable mount in /proc/mounts";
        }
        ALOGW("dashcamd: no usb mount found -> fallback internal (%s)", g_usbFail.c_str());
    }
    if (fellBack) *fellBack = true;
    return g_internalDir;
}

static void ensureDir() {
    mkdir(g_dir.c_str(), 0777);
    chmod(g_dir.c_str(), 0777);
    // 录像目录放 .nomedia：别让媒体扫描器在开机时去索引几百个 20MB 文件
    std::string nm = g_dir + "/.nomedia";
    if (access(nm.c_str(), F_OK) != 0) {
        FILE* f = fopen(nm.c_str(), "w");
        if (f != nullptr) fclose(f);
    }
}

// 某些车机限制 HAL 域写 /data/media/0，这里按顺序找一个真能写的目录
static std::string pickWritableDataDir(const std::string& preferred) {
    // 顺序：用户指定 > App 私有目录（独立运行时可用，App 也能读）> 厂商数据区 > /data/local/tmp
    std::string cands[5] = {preferred,
                            "/data/media/0/Android/data/com.dashcam.viewer/files",
                            "/data/vendor/dashcam",
                            "/data/local/tmp/dashcam",
                            "/data/local/tmp/dashcam"};
    for (auto& c : cands) {
        if (dirWritable(c)) {
            ALOGW("dashcamd: data dir -> %s", c.c_str());
            return c;
        }
        ALOGE("dashcamd: dir not writable: %s (errno=%d)", c.c_str(), errno);
    }
    return cands[2];
}

// 存储清理：把目录裁到 targetUsed 以下（按文件名时间戳，删最旧）
static long long cleanupDirTo(const std::string& dir, long long targetUsed, bool protectEvents) {
    std::vector<std::pair<std::string, long long>> files;
    long long total = 0;
    if (DIR* d = opendir(dir.c_str())) {
        struct dirent* e;
        while ((e = readdir(d)) != nullptr) {
            std::string name = e->d_name;
            if (isVideoName(name)) {
                struct stat st;
                if (stat((dir + "/" + name).c_str(), &st) == 0) {
                    files.emplace_back(name, (long long)st.st_size);
                    total += st.st_size;
                }
            }
        }
        closedir(d);
    }
    if (total <= targetUsed) return total;

    auto isProtected = [&](const std::string& name) {
        if (!protectEvents) return false;
        if (name.size() < 16) return false;
        return access((dir + "/" + name.substr(0, 15) + ".event").c_str(), F_OK) == 0;
    };

    std::sort(files.begin(), files.end());
    for (auto& f : files) {           // 第一轮：普通录像
        if (total <= targetUsed) break;
        if (isProtected(f.first)) continue;
        if (unlink((dir + "/" + f.first).c_str()) == 0) {
            total -= f.second;
            // 顺手删掉这个分段的缩略图源文件（名字前 15 位是分段前缀）
            if (f.first.size() > 15) {
                std::string prefix = f.first.substr(0, 15);
                unlink((dir + "/" + prefix + ".thumb").c_str());

                // 同时删掉 daemon 自己缓存的那批 PNG（.thumbs/<prefix>_<ch>[_w].png），
                // 否则 .thumbs 只增不减，实测能堆到 4000+ 张、约 800MB（2026-11-22）
                std::string cacheDir = dir + "/.thumbs";
                DIR* cd = opendir(cacheDir.c_str());
                if (cd != nullptr) {
                    std::vector<std::string> del;
                    struct dirent* ce;
                    while ((ce = readdir(cd)) != nullptr) {
                        std::string nm = ce->d_name;
                        if (nm.size() > 4 && nm.rfind(prefix, 0) == 0
                                && nm.substr(nm.size() - 4) == ".png") {
                            del.push_back(nm);
                        }
                    }
                    closedir(cd);
                    for (const auto& nm : del) unlink((cacheDir + "/" + nm).c_str());
                }
            }
            ALOGI("dashcamd: removed %s (%lld MB)", f.first.c_str(), f.second / (1024 * 1024));
        }
    }
    for (auto& f : files) {           // 第二轮：实在不够才动紧急
        if (total <= targetUsed) break;
        if (!isProtected(f.first)) continue;
        if (unlink((dir + "/" + f.first).c_str()) == 0) {
            total -= f.second;
            ALOGW("dashcamd: removed EVENT clip %s (%lld MB)", f.first.c_str(),
                  f.second / (1024 * 1024));
        }
    }
    return total;
}

// 磁盘剩余不足时，按需删掉最旧文件（先普通后紧急），返回释放的字节数
static long long freeUpDir(const std::string& dir, bool protectEvents, long long need) {
    if (need <= 0) return 0;
    std::vector<std::pair<std::string, long long>> files;
    if (DIR* d = opendir(dir.c_str())) {
        struct dirent* e;
        while ((e = readdir(d)) != nullptr) {
            std::string name = e->d_name;
            if (isVideoName(name)) {
                struct stat st;
                if (stat((dir + "/" + name).c_str(), &st) == 0) {
                    files.emplace_back(name, (long long)st.st_size);
                }
            }
        }
        closedir(d);
    }
    std::sort(files.begin(), files.end());
    long long freed = 0;
    for (auto& f : files) {
        if (freed >= need) break;
        if (protectEvents && f.first.size() >= 16 &&
            access((dir + "/" + f.first.substr(0, 15) + ".event").c_str(), F_OK) == 0) {
            continue;
        }
        if (unlink((dir + "/" + f.first).c_str()) == 0) {
            freed += f.second;
            ALOGI("dashcamd: freed %s (%lld MB)", f.first.c_str(), f.second / (1024 * 1024));
        }
    }
    return freed;
}

// 存储上限：普通/紧急各占 50%，各自保留 500MB 余量；U 盘按整盘容量计算
// 只做便宜的 statvfs（不扫目录），/status 和"要不要清理"都用它
static void refreshDiskStats() {
    std::string probeDir = g_dir;
    if (g_storagePref == "usb") {
        std::string mount = findUsbMount();
        if (!mount.empty()) probeDir = mount;
    }
    struct statvfs vfs = {};
    if (statvfs(probeDir.c_str(), &vfs) == 0) {
        g_diskFree.store((long long)vfs.f_bavail * (long long)vfs.f_frsize);
        g_diskTotal.store((long long)vfs.f_blocks * (long long)vfs.f_frsize);
    }
}

// 空间够用就**完全不扫目录**：1727 个条目一次全量 stat 实测约 40ms（慢 U 盘上几百 ms~秒级），
// 以前每 60 秒在编码线程里扫一次，就是"每分钟卡一下"的来源。
static void scheduleCleanup() {
    refreshDiskStats();
    const long long freeB = g_diskFree.load();
    const long long totalB = g_diskTotal.load();
    const long long trigger = std::max<long long>(2LL * 1024 * 1024 * 1024, totalB / 10);
    if (freeB < 0 || freeB >= trigger) return;      // 宽裕：跳过
    if (g_cleanupBusy.exchange(true)) return;       // 已经有一个在跑/排队
    g_cleanupPending.store(true);
    ALOGI("dashcamd: 空间紧张（free=%lldMB），排队目录清理", freeB / (1024 * 1024));
}

// 后台清理线程：低优先级，不跟录制抢 CPU/IO
static void cleanupStorage();

static void cleanupTick() {
    static int64_t lastQuotaNs = 0;

        bool pending = g_cleanupPending.exchange(false);
        int64_t now = monoNs();
        // 配额检查：内置存储的 max_mb 以前只在"磁盘快满"时才执行，空间宽裕时永远不删，
        // 车友看到的就是"内置存储不自动删除旧录像"。这里每 5 分钟兜底检查一次。
        // 只对内置存储做周期性配额检查：U 盘配额=整盘，低空间触发就够了，
        // 不必每 5 分钟去扫一遍（U 盘上 1700 个条目还是要点时间的）
        bool quotaDue = (g_storagePref != "usb") && (now - lastQuotaNs > 300LL * 1000000000LL);
        if (!pending && !quotaDue) {
            return;   // 没事就返回，节拍由调度器决定（原来是 200ms 自己数）

        }
        if (quotaDue) lastQuotaNs = now;
        if (g_cleanupBusy.load()) return;      // 上一轮还没跑完
        g_cleanupBusy.store(true);
        const bool lowSpace = pending;
        // 清理要扫上千个目录项，可能几秒 —— 放到独立线程，别把调度器（电源/屏幕检测）堵住。
        // 合成单线程之后这条尤其重要：以前它只堵自己那个线程。
        try {
            std::thread([lowSpace]() {
                const int64_t t0 = monoNs();
                try {
                    cleanupStorage();
                } catch (...) {
                }
                g_cleanupBusy.store(false);
                ALOGI("dashcamd: 目录清理完成（%s），耗时 %lldms（free=%lldMB）",
                      lowSpace ? "低空间" : "配额检查",
                      (long long)((monoNs() - t0) / 1000000), g_diskFree.load() / (1024 * 1024));
            }).detach();
        } catch (...) {
            g_cleanupBusy.store(false);
        }
    }


static void cleanupStorage() {
    const long long MIN_FREE = 500LL * 1024 * 1024;
    long long base = g_maxBytes;
    long long diskFree = -1, diskTotal = -1;

    // 真实剩余/总量：内置和 U 盘都要有，心跳要报给 App
    std::string probeDir = g_dir;
    if (g_storagePref == "usb") {
        std::string mount = findUsbMount();
        if (!mount.empty()) probeDir = mount;
    }
    {
        struct statvfs vfs = {};
        if (statvfs(probeDir.c_str(), &vfs) == 0) {
            diskTotal = (long long)vfs.f_blocks * vfs.f_frsize;
            diskFree = (long long)vfs.f_bavail * vfs.f_frsize;
        }
    }
    g_diskFree.store(diskFree);
    g_diskTotal.store(diskTotal);

    // 配额：
    //   · 内置存储 —— 以 max_mb 为准（设置里那几档就是给它用的），但不超过整盘的 90%；
    //   · U 盘 —— 设置页里「存储上限」是禁用的（只针对内置），这里就**按整盘算**，
    //     否则插个 64GB 的盘、默认 8GB 配额，用户还没法改（3.7.2 之前就是这样）。
    //   注意：1 GB 的下限也要被整盘容量压住 —— 否则插 480MB 的小盘，
    //   配额被抬到 1GB，清理永远等不到"写满"的那一刻，结果写失败。
    const bool onUsb = (g_storagePref == "usb");
    if (onUsb && diskTotal > 0) base = diskTotal;
    long long floorBytes = 1024LL * 1024 * 1024;
    if (diskTotal > 0) {
        long long capByDisk = diskTotal / 100 * 90;
        if (base > capByDisk) base = capByDisk;
        if (floorBytes > capByDisk) floorBytes = capByDisk;
    }
    if (base < floorBytes) base = floorBytes;

    // 配额只在变化时打一条，方便定位"为什么删了这么多"
    static long long lastLoggedBase = -1;
    static int lastLoggedPct = -1;
    if (base != lastLoggedBase || g_emergPct.load() != lastLoggedPct) {
        lastLoggedBase = base;
        lastLoggedPct = g_emergPct.load();
        ALOGI("dashcamd: quota base=%lldMB (disk=%lldMB free=%lldMB) emergency=%d%%",
              base / (1024 * 1024), diskTotal / (1024 * 1024), diskFree / (1024 * 1024),
              g_emergPct.load());
    }

    int pct = g_emergPct.load();
    if (pct < 10) pct = 10;
    if (pct > 80) pct = 80;
    long long emergCap = base / 100 * pct;
    long long normalCap = base - emergCap;

    // 各自裁到 配额 - 500MB，保证始终有余量可写
    cleanupDirTo(g_emergDir, std::max(0LL, emergCap - MIN_FREE), false);
    cleanupDirTo(g_dir, std::max(0LL, normalCap - MIN_FREE), true);

    if (diskFree >= 0 && diskFree < 1024LL * 1024 * 1024) {
        ALOGW("dashcamd: low space on %s: %lld MB free", probeDir.c_str(),
              (long long)(diskFree / (1024 * 1024)));
    }

    // U 盘真实空间不足（盘里还有别的文件）时，继续删最旧的：先普通，再紧急
    if (diskFree >= 0 && diskFree < MIN_FREE) {
        long long need = MIN_FREE - diskFree;
        need -= freeUpDir(g_dir, true, need);
        if (need > 0) freeUpDir(g_emergDir, false, need);
    }

    // 清掉 0 字节的分段文件：进程被杀/重启会留下一个空段，
    // 它在 App 时间轴上是一颗"点开全空"的胶囊（还会盖住后面那段的命中）。
    for (const std::string& dir : {g_dir, g_emergDir}) {
        if (DIR* zd = opendir(dir.c_str())) {
            struct dirent* ze;
            while ((ze = readdir(zd)) != nullptr) {
                std::string name = ze->d_name;
                if (name.size() < 20 || !isVideoName(name)) continue;
                std::string prefix = name.substr(0, 15);
                if (!g_curPrefix.empty() && prefix == g_curPrefix) continue;   // 正在写
                std::string full = dir + "/" + name;
                struct stat zs = {};
                if (stat(full.c_str(), &zs) == 0 && zs.st_size == 0) {
                    unlink(full.c_str());
                    ALOGI("dashcamd: drop 0-byte segment file %s", name.c_str());
                }
            }
            closedir(zd);
        }
    }

    // 清掉没有对应录像的孤儿缩略图
    for (const std::string& dir : {g_dir, g_emergDir}) {
        if (DIR* td = opendir(dir.c_str())) {
            struct dirent* te;
            while ((te = readdir(td)) != nullptr) {
                std::string name = te->d_name;
                if (name.size() < 7 || name.substr(name.size() - 6) != ".thumb") continue;
                std::string prefix = name.substr(0, name.size() - 6);
                bool hasVideo = false;
                for (const char* ch : {"rear", "right", "left", "front"}) {
                    DIR* vd = opendir(dir.c_str());
                    if (vd == nullptr) continue;
                    struct dirent* ve;
                    while ((ve = readdir(vd)) != nullptr) {
                        std::string vn = ve->d_name;
                        if (vn.rfind(prefix + "_" + ch + "_", 0) == 0 && vn.size() > 5 &&
                            isVideoName(vn)) {
                            hasVideo = true;
                            break;
                        }
                    }
                    closedir(vd);
                    if (hasVideo) break;
                }
                if (!hasVideo) unlink((dir + "/" + name).c_str());
            }
            closedir(td);
        }
    }
}

static bool openCodecOnce(Encoder& e) {
    if (e.name.empty()) {
        int idx = (int)(&e - g_enc);
        if (idx >= 0 && idx < NCH) e.name = kNames[idx];
    }
    e.codec = AMediaCodec_createEncoderByType("video/avc");
    if (e.codec == nullptr) {
        ALOGE("dashcamd: createEncoderByType failed");
        return false;
    }
    // 两次尝试：先带高级参数（VBR + 1 秒 GOP），被编码器拒了再退回最小参数。
    // 注意这里设的是 **VBR(1)**，以前注释和日志写成 "CBR" 是笔误 ——
    // 实测这家厂商的编码器开 CBR(2) 反而会丢约 5% 的帧，**不要设**（见 NEXT.md 导出章节）。
    // 编码器格式的定义只在 videoenc.h 一处（录制/导出/诊断共用）。
    for (int attempt = 0; attempt < 2; ++attempt) {
        const bool advanced = (attempt == 0);
        e.codec = AMediaCodec_createEncoderByType("video/avc");
        if (e.codec == nullptr) {
            ALOGE("dashcamd: createEncoderByType failed");
            return false;
        }
        AMediaFormat* fmt = videoenc::format(CH_W, CH_H, g_bitrate, 25, 1,
                                             videoenc::kFmtNv12, advanced);
        media_status_t st = AMEDIA_ERROR_UNKNOWN;
        if (fmt != nullptr) {
            st = AMediaCodec_configure(e.codec, fmt, nullptr, nullptr,
                                       AMEDIACODEC_CONFIGURE_FLAG_ENCODE);
            AMediaFormat_delete(fmt);
        }
        if (st == AMEDIA_OK) break;
        AMediaCodec_delete(e.codec);
        e.codec = nullptr;
        if (advanced) {
            // 某些编码器不认上面这些高级参数：退回只设基本参数
            ALOGW("dashcamd: advanced encoder config failed (%d), retry minimal", (int)st);
            continue;
        }
        ALOGE("dashcamd: configure failed %d", (int)st);
        return false;
    }
    if (AMediaCodec_start(e.codec) != AMEDIA_OK) {
        ALOGE("dashcamd: start failed");
        AMediaCodec_delete(e.codec);
        e.codec = nullptr;
        return false;
    }
    {
        // 把实际拿到的组件名打进日志：OMX.hantro.* = 厂商硬编，c2.android.* = 软件编码。
        // 这条日志是判断"车是不是悄悄掉到软编"的唯一线索，同时更新 g_encSoft 给 /status 和复位逻辑用。
        const int chIdx = (int)(&e - g_enc);
        char* comp = nullptr;
        bool soft = false;
        if (AMediaCodec_getName(e.codec, &comp) == AMEDIA_OK && comp != nullptr) {
            soft = strstr(comp, "c2.android.") != nullptr;
            ALOGI("dashcamd: encoder %s: H.264 Baseline, VBR %d kbps, 25fps, GOP 1s, component=%s",
                  e.name.empty() ? "?" : e.name.c_str(), g_bitrate / 1000, comp);
            if (soft) {
                ALOGW("dashcamd: encoder %s is SOFTWARE (%s) — 硬编实例拿不到",
                      e.name.empty() ? "?" : e.name.c_str(), comp);
            }
            AMediaCodec_releaseName(e.codec, comp);
        } else {
            ALOGI("dashcamd: encoder %s: H.264 Baseline, VBR %d kbps, 25fps, GOP 1s",
                  e.name.empty() ? "?" : e.name.c_str(), g_bitrate / 1000);
        }
        noteEncSoft(chIdx, soft);
    }
    return true;
}

// 开机/重启瞬间 mediacodec 可能还没就绪，重试几次
static bool openCodec(Encoder& e) {
    for (int i = 0; i < 3; i++) {
        if (openCodecOnce(e)) return true;
        usleep(200 * 1000);
    }
    ALOGE("dashcamd: openCodec failed after retries");
    return false;
}

// 只关"输出"（fmp4 writer / 文件句柄），**不动编码器**：切段时编码器保持打开。
//
// 为什么要分开（2026-12-10 车内实测）：厂商 Hantro OMX 核在"关掉 4 个实例、立刻再开"
// 这一段窗口里来不及释放实例，创建会报 InsufficientResources，MediaCodec 就静默退到
// 软件编码 c2.android.avc.encoder —— media.swcodec 从 ~30% 涨到 300%，整机 syscpu 92%。
// 证据：dumpsys media.metrics 里每 60 秒出现一批 lifetime < 20ms 的 OMX.hantro 会话，
// 而把 daemon 停掉后一次性建 4 个硬编实例全部成功 —— 硬编本身没问题，是这个关开竞态。
static void closeSegmentOutputs() {
    for (int i = 0; i < NCH; i++) g_fmp4[i].close();
    for (int i = 0; i < NCH; i++) {
        if (g_enc[i].fp) {
            fclose(g_enc[i].fp);
            g_enc[i].fp = nullptr;
        }
    }
}

// 真正释放编码器：暂停/导出让出 VPU/进程退出时才用。
static void closeCodecs() {
    bool had = false;
    for (int i = 0; i < NCH; i++) {
        if (g_enc[i].codec) {
            had = true;
            AMediaCodec_stop(g_enc[i].codec);
            AMediaCodec_delete(g_enc[i].codec);
            g_enc[i].codec = nullptr;
        }
    }
    // 全释放之后顺手把厂商 OMX 核的实例记账清掉：Hantro 核在客户端 stop/delete 之后
    // 有时候不回收实例槽位，下次打开就报 InsufficientResources，MediaCodec 静默退到
    // c2.android 软件编码（2026-12-10 车内实测：pause→resume 之后 4 路全变软编，syscpu 73%）。
    // 重启 vendor.media.omx 后硬编立刻能重建（tools/codectell 实测 4/4）。
    // 只在"全部释放"这条路径做 —— 单路 stall 回收时其它 3 路还在用硬编，重启会把它们一起带掉。
    if (had) {
        ALOGI("dashcamd: all encoders released -> restart vendor.media.omx (clear hw slots)");
        runCmd("setprop ctl.restart vendor.media.omx 2>&1");
        usleep(500 * 1000);
    }
    for (int i = 0; i < NCH; i++) noteEncSoft(i, false);
}

// 整体复位硬编：关掉全部编码器 → 重启厂商 OMX（清实例记账）→ 全部重开。
// 只在 encodeLoop（单线程喂 4 路）里调用，所以关全部是安全的。
// 触发条件：某一路重开后拿到的是 c2.android（软编）。限频 30 秒，最多连续 3 次。
static bool recoverHwEncoders(const char* why) {
    static std::mutex mu;
    static int64_t lastTryNs = 0;
    static int attempts = 0;
    std::lock_guard<std::mutex> lk(mu);
    const int64_t now = monoNs();
    if (now - lastTryNs < 30LL * 1000000000LL) return false;          // 限频
    if (attempts >= 3 && now - lastTryNs < 300LL * 1000000000LL) return false;
    lastTryNs = now;
    attempts++;
    ALOGW("dashcamd: %s -> 整体复位硬编（关全部编码器 + 重启 vendor.media.omx）", why);
    for (int i = 0; i < NCH; i++) {
        if (g_enc[i].codec != nullptr) {
            AMediaCodec_stop(g_enc[i].codec);
            AMediaCodec_delete(g_enc[i].codec);
            g_enc[i].codec = nullptr;
        }
        noteEncSoft(i, false);
        g_enc[i].lastOutNs = 0;
        g_enc[i].lastFixNs = monoNs();
    }
    runCmd("setprop ctl.restart vendor.media.omx 2>&1");
    usleep(800 * 1000);
    int hw = 0, live = 0;
    for (int i = 0; i < NCH; i++) {
        if (g_enc[i].path.empty()) continue;
        openCodec(g_enc[i]);
        if (g_enc[i].codec != nullptr) {
            live++;
            if (!g_encSoft[i].load()) hw++;
        }
    }
    ALOGI("dashcamd: 复位结果 %d/%d 路硬编（共 %d 路在跑）", hw, live, live);
    return live > 0 && hw == live;
}

static void closeEncoders() {
    closeSegmentOutputs();
    closeCodecs();
}


static void openSegment() {
    g_openSegStartNs.store(monoNs());
    g_openSegStage.store(1);
    closeSegmentOutputs();   // 编码器留着：见 closeSegmentOutputs() 上面的注释
    // 上一段如果被标记为紧急，此时文件已关闭，搬去紧急目录
    if (!g_prevPrefix.empty() && g_emergencySegs.count(g_prevPrefix) > 0) {
        moveSegmentToEmergency(g_prevPrefix);
        g_emergencySegs.erase(g_prevPrefix);
    }

    // 每次切段重新解析 U 盘路径（拔插、格式化后卷名会变）
    if (g_storagePref == "usb") {
        bool fellBack = false;
        std::string current = resolveDir("usb", &fellBack);
        if (current != g_dir) {
            ALOGI("dashcamd: usb path changed %s -> %s", g_dir.c_str(), current.c_str());
            g_dir = current;
            g_emergDir = emergDirFor(g_dir);
        }
    }
    ensureDir();
    g_openSegStage.store(0);
    // 切段时只做 statvfs（微秒级）；空间真紧张才把目录扫描排到低优先级后台线程，
    // 编码线程不再为 1700+ 个条目的 readdir+stat 停顿。
    scheduleCleanup();

    std::string stamp = nowStamp();
    g_prevPrefix = g_curPrefix;
    g_curPrefix = stamp;
    g_segStartNs = monoNs();
    g_thumbPending.store(true);
    int segNo = (int)(time(nullptr) / (g_segSec > 0 ? g_segSec : 60));
    for (int i = 0; i < NCH; i++) {
        char name[256];
        snprintf(name, sizeof(name), "%s/%s_%s_%d.%s", g_dir.c_str(), stamp.c_str(), kNames[i],
                 segNo, g_fmp4Enabled ? "mp4" : "h264");
        g_enc[i].path = name;
        if (g_fmp4Enabled) {
            g_fmp4Path[i] = name;
            g_enc[i].fp = nullptr;
            if (g_csdLen[i][0] > 0 && g_csdLen[i][1] > 0) {
                std::vector<uint8_t> sps(g_csd[i][0], g_csd[i][0] + g_csdLen[i][0]);
                std::vector<uint8_t> pps(g_csd[i][1], g_csd[i][1] + g_csdLen[i][1]);
                bool ok = g_fmp4[i].open(name, CH_W, CH_H, sps, pps);
                ALOGI("dashcamd: fmp4 preopen %s: %d %s", kNames[i], (int)ok, name);
            }
        } else {
            g_enc[i].fp = fopen(name, "wb");
            if (g_enc[i].fp != nullptr) {
                // 文件由 root 创建，权限要放开，否则回放 App（普通应用）读不了
                fchmod(fileno(g_enc[i].fp), 0666);
            }
            if (g_enc[i].fp == nullptr) {
                ALOGE("dashcamd: cannot open %s", name);
            }
        }
        g_enc[i].segNo = segNo;
        g_enc[i].ptsUs = 0;
        g_enc[i].frames = 0;
        g_enc[i].fed = 0;
        g_enc[i].attempts = 0;
        g_enc[i].lastOutNs = 0;
        g_enc[i].lastFixNs = monoNs();  // 从这一刻开始算"多久没出流"
        // 切段不再重开编码器：硬编一旦拿到就留着（关→开会让厂商 OMX 核丢实例）
        if (g_enc[i].codec == nullptr) openCodec(g_enc[i]);
    }
    g_segStart = std::chrono::steady_clock::now();
    ALOGI("dashcamd: new segment %s", stamp.c_str());
}

// 后路摄像头装反了（画面左右镜像），单独做一次水平翻转：
// 只影响 cam0(rear)，录制/实时预览/缩略图都走这里，所以一起修好。
static void convertChannelMirrored(const uint8_t* frame, int cam, uint8_t* dst) {
    uint8_t* Y = dst;
    uint8_t* UV = dst + (size_t)CH_W * CH_H;
    for (int y = 0; y < CH_H; y++) {
        const uint8_t* src = frame + (size_t)(cam + y * NCH) * CAM_W * 2;
        uint8_t* dy = Y + (size_t)y * CH_W;
        uint8_t* uv = ((y & 1) == 0) ? (UV + (size_t)(y / 2) * CH_W) : nullptr;
        for (int x = 0; x < CH_W; x += 2) {
            const int sx = CH_W - 2 - x;                 // 对称位置（保持 U/V 顺序）
            dy[x]     = src[sx * 2];
            dy[x + 1] = src[sx * 2 + 2];
            if (uv != nullptr) {
                uv[x]     = src[sx * 2 + 1];
                uv[x + 1] = src[sx * 2 + 3];
            }
        }
    }
}

// YUYV(行交错) -> NV12，直接写进编码器输入缓冲
static void convertChannel(const uint8_t* frame, int cam, uint8_t* dst) {
    if (cam == 0 && g_rearMirror.load() != 0) {   // cam0 = rear：左右镜像
        convertChannelMirrored(frame, cam, dst);
        return;
    }
    uint8_t* Y = dst;
    uint8_t* UV = dst + (size_t)CH_W * CH_H;
#if defined(__ARM_NEON)
    // NEON：YUYV 的偶数字节是 Y、奇数字节是交错 UV（正好就是 NV12 的 UV 平面）
    // 一次处理 8 个像素，替代原来每 2 像素一次的标量循环（每帧约 200 万次迭代）
    for (int y = 0; y < CH_H; y++) {
        const uint8_t* src = frame + (size_t)(cam + y * NCH) * CAM_W * 2;
        uint8_t* dy = Y + (size_t)y * CH_W;
        uint8_t* uv = UV + (size_t)(y / 2) * CH_W;
        const bool evenRow = ((y & 1) == 0);
        for (int x = 0; x + 16 <= CH_W; x += 16) {   // vld2q_u8 一次 32 字节 = 16 像素
            uint8x16x2_t v = vld2q_u8(src + (size_t)x * 2);
            vst1q_u8(dy + x, v.val[0]);
            if (evenRow) vst1q_u8(uv + x, v.val[1]);
        }
    }
#else
    for (int y = 0; y < CH_H; y++) {
        const uint8_t* src = frame + (size_t)(cam + y * NCH) * CAM_W * 2;
        uint8_t* dy = Y + (size_t)y * CH_W;
        for (int x = 0; x < CH_W; x += 2) {
            uint8_t y0 = src[x * 2];
            uint8_t u = src[x * 2 + 1];
            uint8_t y1 = src[x * 2 + 2];
            uint8_t v = src[x * 2 + 3];
            dy[x] = y0;
            dy[x + 1] = y1;
            if ((y & 1) == 0) {
                uint8_t* uv = UV + (size_t)(y / 2) * CH_W + x;
                uv[0] = u;
                uv[1] = v;
            }
        }
    }
#endif
}

// 去掉 H.264 filler NAL（类型 12）。CBR 模式会插入填充包把码率补齐，
// 裸流回放（App 直接喂 MediaCodec）遇到填充包容易解析失败 → 黑屏。
static size_t stripFillerNals(const uint8_t* in, size_t n, std::vector<uint8_t>& out) {
    out.clear();
    out.reserve(n);
    size_t i = 0;
    size_t copyFrom = 0;
    auto nalTypeAt = [&](size_t pos, size_t& hdrPos) -> int {
        if (pos + 4 <= n && in[pos] == 0 && in[pos + 1] == 0 && in[pos + 2] == 0 && in[pos + 3] == 1) {
            hdrPos = pos + 4;
            return hdrPos < n ? (in[hdrPos] & 0x1F) : -1;
        }
        if (pos + 3 <= n && in[pos] == 0 && in[pos + 1] == 0 && in[pos + 2] == 1) {
            hdrPos = pos + 3;
            return hdrPos < n ? (in[hdrPos] & 0x1F) : -1;
        }
        return -2;   // 不是起始码
    };
    for (i = 0; i + 3 < n;) {
        size_t hdr = 0;
        int t = nalTypeAt(i, hdr);
        if (t == -2) {
            i++;
            continue;
        }
        if (t == 12) {
            // 输出 [copyFrom, i) 保留，跳过这个 NAL 直到下一个起始码
            out.insert(out.end(), in + copyFrom, in + i);
            size_t j = hdr + 1;
            while (j + 3 < n) {
                size_t h2 = 0;
                if (nalTypeAt(j, h2) != -2) break;
                j++;
            }
            copyFrom = j;
            i = j;
            continue;
        }
        i = hdr + 1;
    }
    out.insert(out.end(), in + copyFrom, in + n);
    return out.size();
}

// ---- 实时高清预览：复用录制编码器的 H.264 码流（不再另编）----
#define LIVE_MAGIC 0x31564C44u   // "DLV1"
struct LiveHeader {      // 固定 24 字节（App 侧按同样布局解析）
    uint32_t magic;
    uint16_t ch;        // 0..3
    uint16_t flags;     // bit0=关键帧, bit1=配置包(CSD)
    uint32_t size;
    uint32_t pad;
    int64_t  ptsUs;
};
static std::atomic<int> g_liveClient{-1};
static std::atomic<bool> g_liveRun{true};
static void liveSendRaw(const void* a, size_t an, const void* b, size_t bn) {
    int fd = g_liveClient.load();
    if (fd < 0) return;
    struct iovec iov[2];
    iov[0].iov_base = (void*)a; iov[0].iov_len = an;
    iov[1].iov_base = (void*)b; iov[1].iov_len = bn;
    struct msghdr msg = {};
    msg.msg_iov = iov; msg.msg_iovlen = bn ? 2 : 1;
    ssize_t n = sendmsg(fd, &msg, MSG_NOSIGNAL);
    if (n < 0) {
        int old = g_liveClient.exchange(-1);
        if (old >= 0) close(old);
        ALOGI("dashcamd: live client disconnected");
    }
}

/** 给新连上的客户端补发每路 CSD（SPS+PPS） */
static void liveSendAllConfig() {
    for (int ch = 0; ch < NCH; ch++) {
        if (g_csdLen[ch][0] == 0 && g_csdLen[ch][1] == 0) continue;
        uint8_t buf[264];
        size_t n = 0;
        for (int k = 0; k < 2; k++) {
            if (g_csdLen[ch][k] == 0) continue;
            for (size_t i = 0; i < g_csdLen[ch][k] && n + 4 < sizeof(buf); i++) buf[n++] = g_csd[ch][k][i];
        }
        LiveHeader h{LIVE_MAGIC, (uint16_t)ch, 2, (uint32_t)n, 0, 0};
        liveSendRaw(&h, sizeof(h), buf, n);
    }
}

/** 把一路编码后的码流推给预览客户端 */
static void liveFanout(int ch, const uint8_t* data, size_t size, bool key, int64_t ptsUs) {
    if (g_liveClient.load() < 0 || size == 0 || size > 8u * 1024 * 1024) return;
    LiveHeader h{LIVE_MAGIC, (uint16_t)ch, (uint16_t)(key ? 1 : 0), (uint32_t)size, 0, ptsUs};
    liveSendRaw(&h, sizeof(h), data, size);
}

static void liveServerLoop() {
    setThreadName("mjpeg");
    int srv = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (srv < 0) { ALOGE("dashcamd: live socket failed"); return; }
    struct sockaddr_un addr = {};
    addr.sun_family = AF_UNIX;
    const char* name = "dashcam_live";
    addr.sun_path[0] = '\0';
    memcpy(addr.sun_path + 1, name, strlen(name));
    socklen_t len = offsetof(struct sockaddr_un, sun_path) + 1 + strlen(name);
    if (bind(srv, (struct sockaddr*)&addr, len) < 0) {
        ALOGE("dashcamd: live bind failed: %s", strerror(errno));
        close(srv);
        return;
    }
    listen(srv, 2);
    ALOGI("dashcamd: live preview server listening (@%s, header=%zu)", name, sizeof(LiveHeader));
    while (g_liveRun.load()) {
        int c = accept4(srv, nullptr, nullptr, SOCK_CLOEXEC);
        if (c < 0) { if (errno == EINTR) continue; usleep(200000); continue; }
        int old = g_liveClient.exchange(c);
        if (old >= 0) close(old);
        ALOGI("dashcamd: live client connected");
        liveSendAllConfig();
    }
    close(srv);
}

// ---- 实时 HLS：把编码器输出封成 MPEG-TS 分段，ExoPlayer 直接当直播播 ----
#define HLS_SEGS 6          // 保留 6 个分段
#define HLS_SEG_MS 1000     // 目标分段时长

static int64_t monoMs() { return monoNs() / 1000000LL; }

static void tsPut(std::vector<uint8_t>& out, int pid, bool start, uint8_t& cc,
                  const uint8_t* payload, size_t len, bool pcr, int64_t pcrBase) {
    while (len > 0 || start) {
        uint8_t pkt[188];
        memset(pkt, 0xFF, sizeof(pkt));
        int af = 0;
        int hdr = 4;
        bool needPcr = pcr;
        if (needPcr) {
            af = 1;
            hdr = 4 + 2 + 6;      // af 长度字节 + flags + PCR
        }
        size_t room = 188 - hdr;
        size_t take = len < room ? len : room;
        bool pusi = start;
        pkt[0] = 0x47;
        pkt[1] = (uint8_t)((pusi ? 0x40 : 0) | ((pid >> 8) & 0x1F));
        pkt[2] = (uint8_t)(pid & 0xFF);
        if (af) {
            pkt[3] = (uint8_t)(0x30 | (cc & 0x0F));
            pkt[4] = 7;
            pkt[5] = 0x10;
            // 6 字节 PCR（33 位基 + 9 位扩展）
            uint64_t base = (uint64_t)pcrBase;
            pkt[6] = (uint8_t)(base >> 25);
            pkt[7] = (uint8_t)(base >> 17);
            pkt[8] = (uint8_t)(base >> 9);
            pkt[9] = (uint8_t)(base >> 1);
            pkt[10] = (uint8_t)(((base & 1) << 7) | 0x7E);
            pkt[11] = 0;
        } else {
            pkt[3] = (uint8_t)(0x10 | (cc & 0x0F));
        }
        if (take > 0) memcpy(pkt + hdr, payload, take);
        out.insert(out.end(), pkt, pkt + 188);
        cc = (uint8_t)((cc + 1) & 0x0F);
        payload += take;
        len -= take;
        start = false;
        pcr = false;
    }
}

/** CRC32/MPEG-2（TS 的 PAT/PMT 必须带正确 CRC，否则解封装器直接丢弃段） */
static uint32_t tsCrc32(const uint8_t* p, size_t n) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) {
        crc ^= (uint32_t)p[i] << 24;
        for (int b = 0; b < 8; b++) {
            crc = (crc & 0x80000000u) ? ((crc << 1) ^ 0x04C11DB7u) : (crc << 1);
        }
    }
    return crc;
}

static void tsWritePatPmt(std::vector<uint8_t>& out, HlsChan& h) {
    // PAT（PID 0）→ PMT(PID 0x1000)
    uint8_t pat[32];
    int n = 0;
    pat[n++] = 0x00;                 // pointer_field
    pat[n++] = 0x00;                 // table_id
    pat[n++] = 0xB0; pat[n++] = 0x0D;
    pat[n++] = 0x00; pat[n++] = 0x01; // tsid
    pat[n++] = 0xC1;                 // version/current
    pat[n++] = 0x00; pat[n++] = 0x00;
    pat[n++] = 0x00; pat[n++] = 0x01; // program 1
    pat[n++] = 0xF0; pat[n++] = 0x00; // PMT PID 0x1000（0xE0|(0x1000>>8)）
    {
        uint32_t crc = tsCrc32(pat + 1, (size_t)(n - 1));
        pat[n++] = (uint8_t)(crc >> 24);
        pat[n++] = (uint8_t)(crc >> 16);
        pat[n++] = (uint8_t)(crc >> 8);
        pat[n++] = (uint8_t)crc;
    }
    tsPut(out, 0, true, h.ccPat, pat, (size_t)n, false, 0);

    uint8_t pmt[32];
    n = 0;
    pmt[n++] = 0x00;
    pmt[n++] = 0x02;
    pmt[n++] = 0xB0; pmt[n++] = 0x12;
    pmt[n++] = 0x00; pmt[n++] = 0x01;
    pmt[n++] = 0xC1;
    pmt[n++] = 0x00; pmt[n++] = 0x00;
    pmt[n++] = 0xE1; pmt[n++] = 0x00;  // PCR PID = 0x100
    pmt[n++] = 0xF0; pmt[n++] = 0x00;
    pmt[n++] = 0x1B;                   // H.264
    pmt[n++] = 0xE1; pmt[n++] = 0x00;  // ES PID 0x100
    pmt[n++] = 0xF0; pmt[n++] = 0x00;
    {
        uint32_t crc = tsCrc32(pmt + 1, (size_t)(n - 1));
        pmt[n++] = (uint8_t)(crc >> 24);
        pmt[n++] = (uint8_t)(crc >> 16);
        pmt[n++] = (uint8_t)(crc >> 8);
        pmt[n++] = (uint8_t)crc;
    }
    tsPut(out, 0x1000, true, h.ccPmt, pmt, (size_t)n, false, 0);
}

/** 找第一个 NAL 类型；hasSlice 表示有真正的图像数据（1/5） */
static bool hlsHasSlice(const uint8_t* d, size_t n) {
    for (size_t i = 0; i + 4 < n; i++) {
        size_t hdr = 0;
        if (d[i] == 0 && d[i+1] == 0 && d[i+2] == 0 && d[i+3] == 1) hdr = i + 4;
        else if (d[i] == 0 && d[i+1] == 0 && d[i+2] == 1) hdr = i + 3;
        else continue;
        if (hdr >= n) break;
        int t = d[hdr] & 0x1F;
        if (t == 1 || t == 5) return true;
        if (t == 7 || t == 8 || t == 9 || t == 6) { i = hdr - 1; continue; }
        i = hdr - 1;
    }
    return false;
}

/** 一路码流写入当前 TS 分段；关键帧处切段 */
static void hlsFeed(int ch, const uint8_t* data, size_t size, bool key, int64_t ptsUs) {
    // 没人看就别封 TS（30 秒内有请求才干活）
    if (monoMs() - g_hlsLastReqMs.load() > 30000) return;
    HlsChan& h = g_hls[ch];
    std::lock_guard<std::mutex> lk(h.mu);
    // 只有参数集/SEI 的缓冲：攒起来拼到下一个 slice，否则解封装器会报
    // "sampleMetadata without data"
    if (!hlsHasSlice(data, size)) {
        h.pending.insert(h.pending.end(), data, data + size);
        if (h.pending.size() > 64 * 1024) h.pending.clear();
        return;
    }
    // 标准做法：每个访问单元前插 AUD（NAL type 9），解封装器靠它切帧
    static const uint8_t kAud[6] = {0x00, 0x00, 0x00, 0x01, 0x09, 0xF0};
    std::vector<uint8_t> merged;
    merged.reserve(sizeof(kAud) + h.pending.size() + size);
    merged.insert(merged.end(), kAud, kAud + sizeof(kAud));
    if (!h.pending.empty()) {
        merged.insert(merged.end(), h.pending.begin(), h.pending.end());
        h.pending.clear();
    }
    merged.insert(merged.end(), data, data + size);
    const uint8_t* payload = merged.data();
    size_t payloadSize = merged.size();
    int64_t now = monoMs();
    if (h.cur.empty()) {
        tsWritePatPmt(h.cur, h);
        h.curStartMs = now;
    } else if (key && now - h.curStartMs >= HLS_SEG_MS) {
        HlsSeg seg;
        seg.data.swap(h.cur);
        seg.seq = h.nextSeq++;
        seg.durMs = now - h.curStartMs;
        h.segs.push_back(std::move(seg));
        while ((int)h.segs.size() > HLS_SEGS) h.segs.pop_front();
        tsWritePatPmt(h.cur, h);
        h.curStartMs = now;
    }
    // PES 封装
    int64_t pts90 = ptsUs * 9 / 100;    // 90kHz
    std::vector<uint8_t> pes;
    pes.reserve(payloadSize + 20);
    pes.push_back(0x00); pes.push_back(0x00); pes.push_back(0x01); pes.push_back(0xE0);
    // 视频 PES 用 0 表示"长度不定"（IDR 可能 90KB+，16 位长度装不下）
    pes.push_back(0);
    pes.push_back(0);
    pes.push_back(0x84);       // '10' + data_alignment_indicator=1（PES 从访问单元开始）
    pes.push_back(0x80);       // PTS only
    pes.push_back(5);
    pes.push_back((uint8_t)(0x21 | ((pts90 >> 29) & 0x0E)));
    pes.push_back((uint8_t)(pts90 >> 22));
    pes.push_back((uint8_t)(((pts90 >> 14) & 0xFE) | 1));
    pes.push_back((uint8_t)(pts90 >> 7));
    pes.push_back((uint8_t)(((pts90 << 1) & 0xFE) | 1));
    pes.insert(pes.end(), payload, payload + payloadSize);
    tsPut(h.cur, 0x100, true, g_esCc[ch], pes.data(), pes.size(), true, pts90);
    h.lastMs = now;
}

static void drainOutput(Encoder& e) {
    if (e.codec == nullptr) return;
    AMediaCodecBufferInfo info;
    for (;;) {
        ssize_t oi = AMediaCodec_dequeueOutputBuffer(e.codec, &info, 0);
        if (oi == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
            AMediaFormat* ofmt = AMediaCodec_getOutputFormat(e.codec);
            int fmp4Ch = (int)(&e - g_enc);
            if (ofmt) {
                int ci = 0;
                for (const char* key : {"csd-0", "csd-1"}) {
                    void* data = nullptr;
                    size_t size = 0;
                    if (AMediaFormat_getBuffer(ofmt, key, &data, &size) && data && size) {
                        if (e.fp && fwrite(data, 1, size, e.fp) != size) g_writeFail.store(1);
                        // 存一份给实时预览用
                        int ch = (int)(&e - g_enc);
                        if (ch >= 0 && ch < NCH && size <= sizeof(g_csd[ch][ci])) {
                            memcpy(g_csd[ch][ci], data, size);
                            g_csdLen[ch][ci] = size;
                        }
                    }
                    ci++;
                }
                if (g_fmp4Enabled && fmp4Ch >= 0 && fmp4Ch < NCH &&
                    !g_fmp4Path[fmp4Ch].empty() && !g_fmp4[fmp4Ch].isOpen() &&
                    g_csdLen[fmp4Ch][0] > 0 && g_csdLen[fmp4Ch][1] > 0) {
                    std::vector<uint8_t> sps(g_csd[fmp4Ch][0], g_csd[fmp4Ch][0] + g_csdLen[fmp4Ch][0]);
                    std::vector<uint8_t> pps(g_csd[fmp4Ch][1], g_csd[fmp4Ch][1] + g_csdLen[fmp4Ch][1]);
                    bool ok = g_fmp4[fmp4Ch].open(g_fmp4Path[fmp4Ch], CH_W, CH_H, sps, pps);
                    ALOGI("dashcamd: fmp4 %s %s: %s", ok ? "open" : "FAILED",
                          kNames[fmp4Ch], g_fmp4Path[fmp4Ch].c_str());
                }
                liveSendAllConfig();
            }
            if (ofmt) AMediaFormat_delete(ofmt);
            continue;
        }
        if (oi < 0) break;
        if (info.size > 0) {
            size_t cap = 0;
            uint8_t* out = AMediaCodec_getOutputBuffer(e.codec, oi, &cap);
            if (out) {
                static std::vector<uint8_t> filtered;
                const uint8_t* wdata = out + info.offset;
                size_t wsize = info.size;
                stripFillerNals(wdata, wsize, filtered);
                wdata = filtered.data();
                wsize = filtered.size();
                size_t n = e.fp ? fwrite(wdata, 1, wsize, e.fp) : wsize;
                int chIdx = (int)(&e - g_enc);
                if (wsize == 0) {
                    // 全是 filler/无效 NAL：丢掉，别给解封装器制造空包
                    AMediaCodec_releaseOutputBuffer(e.codec, oi, false);
                    continue;
                }
                if (chIdx >= 0 && chIdx < NCH) {
                    bool isKey = (info.flags & AMEDIACODEC_BUFFER_FLAG_KEY_FRAME) != 0;
                    if (!isKey) {
                        for (size_t bi = 0; bi + 4 < wsize; bi++) {
                            if (wdata[bi] == 0 && wdata[bi+1] == 0 && wdata[bi+2] == 0 && wdata[bi+3] == 1) {
                                if ((wdata[bi+4] & 0x1F) == 5) isKey = true;
                                break;
                            }
                        }
                    }
                    liveFanout(chIdx, wdata, wsize, isKey, info.presentationTimeUs);
                    hlsFeed(chIdx, wdata, wsize, isKey, info.presentationTimeUs);
                    if (g_fmp4Enabled && chIdx >= 0 && chIdx < NCH && g_fmp4[chIdx].isOpen()) {
                        g_fmp4[chIdx].addAnnexB(wdata, wsize, info.presentationTimeUs, isKey);
                    }
                }
                if (n != wsize) {
                    // 写失败（拔盘/写满/只读）：不能静默，否则"显示在录、实际全丢"
                    if (g_writeFail.exchange(1) == 0) {
                        ALOGE("dashcamd: write failed %s: wrote %zu/%d errno=%d %s",
                              e.path.c_str(), n, (int)wsize, errno, strerror(errno));
                    }
                    g_writeFailSeen.store(1);
                }
                e.lastOutNs = monoNs();
            }
        }
        AMediaCodec_releaseOutputBuffer(e.codec, oi, false);
    }
}

// ---- EVS 服务句柄 ----
// HAL 会被外部重启：powerOffLoop 下电停服务、OverlayService 熄屏/亮屏停启服务。
// 原 proxy 在服务重启后变成 DEAD_OBJECT，如果不重新 getService()，
// openCamera 会永远失败 —— 表现就是"上电后一直不录，直到进程被重启"。
static std::mutex g_evsMu;
static android::sp<IEvsEnumerator> g_evsEnum;

// EVS 相机/HAL 进程死亡通知：HAL 一死立刻重开，不用等 25 秒帧超时
static std::atomic<bool> g_camDied{false};
static std::mutex g_camDeathMu;
static std::condition_variable g_camDeathCv;
struct CamDeathRecipient : public android::hardware::hidl_death_recipient {
    void serviceDied(uint64_t, const android::wp<android::hidl::base::V1_0::IBase>&) override {
        {
            std::lock_guard<std::mutex> lk(g_camDeathMu);
            g_camDied.store(true);
        }
        g_camDeathCv.notify_all();   // 立刻叫醒 camWatch，别再等满 3 秒
    }
};
static android::sp<CamDeathRecipient> g_camDeath;


static void watchCameraDeath(const android::sp<IEvsCamera>& cam) {
    if (cam == nullptr) return;
    if (g_camDeath == nullptr) g_camDeath = new CamDeathRecipient();
    auto r = cam->linkToDeath(g_camDeath, 0);
    if (!r.isOk() || !r.withDefault(false)) {
        ALOGW("dashcamd: linkToDeath(camera) failed");
    }
}

// HIDL 的 Return<> 必须检查：不检查的话析构时会 assertOk() 直接 abort。
// 之前下电时 ctl.stop 掉 EVS HAL，closeCamera/stopVideoStream 返回 DEAD_OBJECT，
// 进程就 SIGABRT 了（tombstone_19）。这两个包装统一兜住。
static void closeCameraChecked(const android::sp<IEvsEnumerator>& en,
                               const android::sp<IEvsCamera>& cam) {
    if (en == nullptr || cam == nullptr) return;
    auto r = en->closeCamera(cam);
    if (!r.isOk()) ALOGW("dashcamd: closeCamera: %s", r.description().c_str());
}

// doneWithFrame 同样是 HIDL 的 Return<>：引擎/厂商 HAL 重启时这里返回 DEAD_OBJECT，
// 不检查就会在析构时 assertOk() → SIGABRT（车机 tombstones 43/44 就是这么挂的）。
static void doneWithFrameChecked(const android::sp<IEvsCamera>& cam,
                                 const android::hardware::automotive::evs::V1_0::BufferDesc& b) {
    if (cam == nullptr) return;
    auto r = cam->doneWithFrame(b);
    if (!r.isOk()) {
        static int64_t lastWarn = 0;
        if (monoNs() - lastWarn > 5000000000LL) {
            lastWarn = monoNs();
            ALOGW("dashcamd: doneWithFrame: %s", r.description().c_str());
        }
    }
}

static void stopStreamChecked(const android::sp<IEvsCamera>& cam) {
    if (cam == nullptr) return;
    auto r = cam->stopVideoStream();
    if (!r.isOk()) ALOGW("dashcamd: stopVideoStream: %s", r.description().c_str());
}

static android::sp<IEvsEnumerator> evsEnumerator() {
    std::lock_guard<std::mutex> lk(g_evsMu);
    if (g_evsEnum == nullptr) g_evsEnum = IEvsEnumerator::getService();
    return g_evsEnum;
}

// 丢弃旧句柄并重新解析（HAL 重启后必须调用）
static bool evsReconnect(const char* why) {
    std::lock_guard<std::mutex> lk(g_evsMu);
    g_evsEnum = IEvsEnumerator::getService();
    static int64_t lastLog = 0;
    static int fails = 0;
    if (monoNs() - lastLog > 5000000000LL) {
        lastLog = monoNs();
        if (g_evsEnum != nullptr) {
            ALOGW("dashcamd: EVS reconnected (%s, %d fails before)", why, fails);
            fails = 0;
        } else {
            ALOGE("dashcamd: EVS service unavailable after reconnect (%s)", why);
            fails++;
        }
    }
    return g_evsEnum != nullptr;
}

class Sink : public IEvsCameraStream {
  public:
    // camera 由相机监视线程写、厂商投递线程读，加锁避免 sp 竞争
    android::sp<IEvsCamera> getCamera() {
        std::lock_guard<std::mutex> lk(mu_);
        return camera_;
    }
    void setCamera(const android::sp<IEvsCamera>& c) {
        std::lock_guard<std::mutex> lk(mu_);
        camera_ = c;
    }

    android::hardware::Return<void> deliverFrame(const BufferDesc& b) override {
        android::sp<IEvsCamera> cam = getCamera();
        if (b.width != CAM_W || b.height != CAM_H) {
            doneWithFrameChecked(cam, b);
            return Void();
        }
        const native_handle_t* nh = b.memHandle.getNativeHandle();
        if (nh == nullptr || nh->numFds < 1) {
            doneWithFrameChecked(cam, b);
            return Void();
        }
        uint64_t seq = g_totalFrames.fetch_add(1);
        g_lastFrameNs.store(monoNs());
        // 待机恢复检测：锁车待机时 BOOTTIME 继续走、MONOTONIC 不动，醒来后两者差值会突然变大。
        // 以前靠 frameWatchdog 每 3 秒采样发现；现在帧本来就在来，顺手比一下 —— 零额外唤醒。
        {
            static int64_t lastDriftNs = 0;
            const int64_t drift = bootNs() - monoNs();
            if (lastDriftNs != 0 && drift - lastDriftNs > 3LL * 1000000000LL) {
                const int64_t secs = (drift - lastDriftNs) / 1000000000LL;
                g_wakeHoldoffUntilMs.store((monoNs() + 25LL * 1000000000LL) / 1000000);
                g_lastFrameNs.store(monoNs());   // 重新计时，别马上重开相机
                ALOGI("dashcamd: resumed from standby (%llds), hold off camera for 25s",
                      (long long)secs);
            }
            lastDriftNs = drift;
        }
        if (seq % 50 == 0) ALOGI("dashcamd: frame #%llu", (unsigned long long)seq);

        // 只入队：拷贝和转换都在编码线程做，投递线程立刻返回，
        // 厂商 360 的送帧不再被我们拖慢（以前这里要 memcpy 8MB）。
        {
            int slot = -1;
            {
                std::lock_guard<std::mutex> sl(g_slotMu);
                if (!g_freeSlots.empty()) {
                    slot = g_freeSlots.back();
                    g_freeSlots.pop_back();
                }
            }
            if (slot < 0) {
                // 队列满了：**回收最旧的一帧**（它已经过期），用它的槽位接新帧。
                // 这样永远不会因为"队列满"丢掉刚到的帧 —— 录制/补盲要的都是最新画面。
                QueuedFrame old{};
                bool got = false;
                {
                    std::lock_guard<std::mutex> lk(g_qmutex);
                    if (!g_queue.empty()) {
                        old = g_queue.front();
                        g_queue.pop_front();
                        got = true;
                    }
                }
                if (got) {
                    doneWithFrameChecked(old.cam, old.desc);   // 归还厂商 buffer
                    slot = old.slot;
                    g_dropped.fetch_add(1);
                    static int64_t lastSlotWarn = 0;
                    if (monoNs() - lastSlotWarn > 5000000000LL) {
                        lastSlotWarn = monoNs();
                        ALOGW("dashcamd: queue full -> recycled oldest frame (kept newest)");
                    }
                } else {
                    doneWithFrameChecked(cam, b);
                    g_dropped.fetch_add(1);
                    return Void();
                }
            }
            std::lock_guard<std::mutex> lock(g_qmutex);
            QueuedFrame q;
            q.slot = slot;
            q.desc = b;
            q.cam = cam;
            q.ptsUs = (int64_t)(g_captureSeq++ * 1000000ULL / 25);
            q.enqueueNs = monoNs();
            g_queue.push_back(q);
            g_qcv.notify_one();
        }
        return Void();   // 注意：不在这里 doneWithFrame，编码线程拷完才还
    }

  private:
    std::mutex mu_;
    android::sp<IEvsCamera> camera_;
};

// 编码线程：从槽位取帧 -> 转 NV12 -> 喂 4 个编码器
static void encodeLoop() {
    setThreadName("encode");
    bool encPaused = false;
    int64_t lastWriteFix = 0;
    while (g_running.load()) {
        // 兜底：这一轮里任何异常（最典型是 fMP4 写片段时 vector 申请内存失败 bad_alloc）
        // 都不许带走整个录制进程 —— 2026-12-10 实车就是这么崩的（SIGABRT in encode），
        // 重启后还连带掉到软编把车机拖死。丢一帧/一段，比整个进程没了强。
        try {
        for (int i = 0; i < NCH; i++) g_enc[i].name = kNames[i];
        loadSettings();

        // U 盘后插/重新插上：每 5 秒试一次（不依赖配置文件有没有变）
        if (retryUsbStorage()) {
            ALOGI("dashcamd: storage now %s", g_dir.c_str());
            openSegment();
        }

        if (g_forceNewSegment.exchange(false)) {
            ALOGI("dashcamd: storage changed -> new segment in %s", g_dir.c_str());
            openSegment();
        }

        // 写盘失败（拔盘 / 写满 / 只读）→ 立刻重新解析存储并换段。
        // 冷却 10 秒，避免存储彻底坏掉时反复开关编码器。
        if (g_writeFail.exchange(0) == 1 && monoNs() - lastWriteFix > 10LL * 1000000000LL) {
            lastWriteFix = monoNs();
            ALOGW("dashcamd: recovering from write failure -> re-resolve storage, new segment");
            openSegment();
        }
        // 录制模式：0=自动（看 paused） 1=手动（看标记文件） 2=D 挡触发（看档位）
        int recMode = g_recMode.load();
        bool wantPause;
        if (recMode == 1) {
            wantPause = !g_recOnPath.empty() && access(g_recOnPath.c_str(), F_OK) != 0;
        } else {
            wantPause = g_paused.load();
        }
        // 停车录制到点（park_hours=0 时一停车就到点）：停录，让车机能睡
        if (parkStopDue()) wantPause = true;

        // 熄屏不再暂停录制（2026-11-26 用户决定）：
        // 新引擎自己持有相机并分发，daemon 只是订阅者，熄屏释放相机没有意义；
        // 录像是否继续由"车机是否还带电"决定，锁车后系统自然断电。
        // if (g_screenOff.load()) wantPause = true;
        // 导出合成要独占 VPU：录制的 4 个编码器先让出来（导出完自动恢复）
        if (g_exportHold.load()) wantPause = true;
        g_effPaused.store(wantPause);
        if (wantPause) {
            if (!encPaused) {
                // 暂停要真的把编码器还回去：编解码共用 VPU，不释放的话四路回放申请不到解码器
                closeEncoders();
                encPaused = true;
                ALOGI("dashcamd: paused -> encoders released");
            }
            // 暂停期间：每 200ms 留一帧给补盲（打转向灯时还能弹窗），其余照旧丢弃
            {
                QueuedFrame pick{};
                bool havePick = false;
                static int64_t lastBlindPick = 0;
                int64_t nowB = monoNs();
                {
                    std::lock_guard<std::mutex> lock(g_qmutex);
                    if (!g_queue.empty() && nowB - lastBlindPick > 200000000LL) {
                        pick = g_queue.back();     // 取最新的一帧
                        g_queue.pop_back();
                        havePick = true;
                        lastBlindPick = nowB;
                    }
                }
                if (havePick) {
                    const size_t fsz = (size_t)pick.desc.height * pick.desc.stride * 2;
                    const native_handle_t* nh2 = pick.desc.memHandle.getNativeHandle();
                    void* mp = MAP_FAILED;
                    if (nh2 != nullptr && nh2->numFds >= 1) {
                        mp = mmap(nullptr, fsz, PROT_READ, MAP_SHARED, nh2->data[0], 0);
                    }
                    uint8_t* fb = nullptr;
                    {
                        std::lock_guard<std::mutex> sl(g_slotMu);
                        if (g_slotSize == fsz) fb = g_slotBuf[pick.slot];
                    }
                    if (mp != MAP_FAILED && fb != nullptr) {
                        memcpy(fb, mp, fsz);
                    }
                    if (mp != MAP_FAILED) munmap(mp, fsz);
                    doneWithFrameChecked(pick.cam, pick.desc);
                    std::lock_guard<std::mutex> sl(g_slotMu);
                    g_freeSlots.push_back(pick.slot);
                }
            }
            {
                std::lock_guard<std::mutex> lock(g_qmutex);
                for (auto& q : g_queue) {   // 暂停期间的帧不要，但 buffer 和槽位必须归还
                    doneWithFrameChecked(q.cam, q.desc);
                    std::lock_guard<std::mutex> sl(g_slotMu);
                    g_freeSlots.push_back(q.slot);
                }
                g_queue.clear();
            }
            // 暂停期间必须睡：以前直接 continue，整条编码线程会满速自旋烧掉一个核。
            // 心跳由独立线程写，这里只等 100ms（或等到有新帧/退出信号）。
            {
                std::unique_lock<std::mutex> lock(g_qmutex);
                g_qcv.wait_for(lock, std::chrono::milliseconds(recIdle() ? 10000 : 100));
            }
            continue;
        }
        if (encPaused) {
            encPaused = false;
            {
                std::lock_guard<std::mutex> lock(g_qmutex);
                for (auto& q : g_queue) {
                    doneWithFrameChecked(q.cam, q.desc);
                    std::lock_guard<std::mutex> sl(g_slotMu);
                    g_freeSlots.push_back(q.slot);
                }
                g_queue.clear();
            }
            g_segStart = std::chrono::steady_clock::now();
            openSegment();
            ALOGI("dashcamd: resumed -> new segment");
        }

        QueuedFrame qf;
        {
            std::unique_lock<std::mutex> lock(g_qmutex);
            g_qcv.wait_for(lock, std::chrono::milliseconds(recIdle() ? 10000 : 100),
                           [] { return !g_queue.empty() || !g_running.load(); });
            if (g_queue.empty()) continue;
            qf = g_queue.front();
            g_queue.pop_front();
        }

        // 把厂商 buffer 拷到普通内存（厂商 buffer 是 DMA 内存，CPU 逐像素读只有 ~45MB/s）
        // 拷贝放在编码线程做，投递线程不参与。
        size_t frameSize = (size_t)qf.desc.height * qf.desc.stride * 2;
        const native_handle_t* nh = qf.desc.memHandle.getNativeHandle();
        void* mapped = MAP_FAILED;
        size_t mapLen = frameSize;   // 实际映射长度，munmap 要用它
        if (nh != nullptr && nh->numFds >= 1) {
            // 厂商全景帧前面有 64 字节帧头（32 个 0 + 8 字节序号/时间戳 + 24 个 0）。
            // 直接从 0 读会让整帧右移 32 px：每行左边混进上一行（另一路相机）的尾巴，
            // 实测缝在第 31/32 列；后路镜像后看起来就在右侧。所以这里多映射 64 字节、
            // 检测到全 0 帧头就从 +64 开始拷。
            // 注意：munmap 必须用**同一个长度**。以前映射 frameSize+64、解映射只给 frameSize，
            // 而 frameSize 正好是页对齐的（1280*3200*2 = 2000 页），于是每帧漏掉 1 个 VMA。
            // 25fps 下 43 分钟就能把 vm.max_map_count(65530) 用光 —— 之后 mmap/pthread_create
            // 全部失败：HTTP 线程起不来（App 提示"读取状态失败"）、编码器也开不出来。
            // 2026-12-10 车内实测：maps=65531 / max=65530，dmabuf 映射 64290 个。
            mapLen = frameSize + 64;
            mapped = mmap(nullptr, mapLen, PROT_READ, MAP_SHARED, nh->data[0], 0);
            if (mapped == MAP_FAILED) {
                mapLen = frameSize;
                mapped = mmap(nullptr, mapLen, PROT_READ, MAP_SHARED, nh->data[0], 0);
            }
        }
        uint8_t* frame = nullptr;
        {
            std::lock_guard<std::mutex> sl(g_slotMu);
            if (g_slotSize != frameSize) {
                // 帧尺寸（含 stride 填充）与预分配的不一致：重分配一次，之后不再变
                ALOGI("dashcamd: frame size %zu (w=%u stride=%u h=%u), realloc slots",
                      frameSize, qf.desc.width, qf.desc.stride, qf.desc.height);
                for (int i = 0; i < SLOTS; i++) {
                    free(g_slotBuf[i]);
                    g_slotBuf[i] = (uint8_t*)malloc(frameSize);
                }
                g_slotSize = frameSize;
            }
            frame = g_slotBuf[qf.slot];
        }
        if (mapped != MAP_FAILED && frame != nullptr) {
            const uint8_t* src = (const uint8_t*)mapped;
            bool zeroHead = true;
            for (size_t i = 0; i < 32; i++) {
                if (src[i] != 0) { zeroHead = false; break; }
            }
            if (zeroHead && frameSize > 64) src += 64;
            memcpy(frame, src, frameSize);
            // qf.desc.stride 是**像素**步长（frameSize = h * stride * 2），
            // 这里要的是字节步长。以前直接传 stride，行偏移只有半行，
            // 出来的图是「右半行 2y + 左半行 2y+1」的错位拼接（x=640 处一道竖缝 + 隔行梳状）。
            captureSnapshots(frame, (int)qf.desc.stride * 2);
            if (g_panoDumpReq.exchange(false)) {
                FILE* pf = fopen("/data/local/tmp/pano.raw", "wb");
                if (pf != nullptr) {
                    fwrite(frame, 1, (size_t)((int)qf.desc.stride * 2) * CAM_H, pf);
                    fclose(pf);
                    ALOGI("dashcamd: pano dumped %dx%d stride=%d px", CAM_W, CAM_H, (int)qf.desc.stride);
                }
            }
        } else if (frame == nullptr) {
            ALOGW("dashcamd: no slot buffer");
        }
        if (mapped != MAP_FAILED) munmap(mapped, mapLen);
        doneWithFrameChecked(qf.cam, qf.desc);   // 拷完立刻归还（带 isOk 检查）
        if (frame == nullptr) {
            std::lock_guard<std::mutex> sl(g_slotMu);
            g_freeSlots.push_back(qf.slot);
            continue;
        }

        auto elapsed = std::chrono::steady_clock::now() - g_segStart;
        if (g_segSec > 0 &&
            std::chrono::duration_cast<std::chrono::seconds>(elapsed).count() >= g_segSec) {
            openSegment();
        }

        // 写成功才清标记：首帧异常时下一帧继续补，避免整段没有缩略图
        if (g_thumbPending.load() && writeSegmentThumb((uint8_t*)frame)) {
            g_thumbPending.store(false);
        }
        maybeSendPreview((uint8_t*)frame);

        // 悬浮窗"紧急保存"请求（限频 1 秒检查一次）
        {
            static int64_t lastReq = 0;
            int64_t nowReq = monoNs();
            if (nowReq - lastReq > 1000000000LL) {
                lastReq = nowReq;
                handleProtectRequest();
                handleFormatRequest();
            }
        }

        // 撞击事件：标记当前段与上一段，循环删除时保留
        if (g_eventEnabled.load() && g_impactPending.exchange(false)) {
            char reason[64];
            snprintf(reason, sizeof(reason), "impact %.1fg", g_impactMag.load() / 9.80665f);
            protectRecentSegments(6, reason);   // 当前段 + 前 5 段
        }

        int64_t ptsUs = qf.ptsUs;
        int64_t frameT0 = monoNs();
        for (int ch = 0; ch < NCH; ch++) {
            Encoder& e = g_enc[ch];
            const int64_t nowNs = monoNs();
            e.attempts++;
            // 自愈：编码器缺失 / 文件没打开 / 长时间不出码流
            // fMP4 模式没有 raw FILE*；writer 由 drainOutput 的 format-changed 打开，
            // 这里不能因为它还没打开就跳过 drainOutput，否则永远打不开。
            bool fileOk = g_fmp4Enabled ? true : (e.fp != nullptr);
            bool needFix = (e.codec == nullptr) || (!g_fmp4Enabled && !fileOk);
            int64_t since = e.lastOutNs > 0 ? e.lastOutNs : e.lastFixNs;
            if (!needFix && e.codec != nullptr && e.attempts > 30 &&
                nowNs - since > 5LL * 1000000000LL) {
                needFix = true;
                ALOGW("dashcamd: channel %d stalled (no output 5s), recycling encoder", ch);
            }
            if (needFix && nowNs - e.lastFixNs > 2000000000LL) {
                e.lastFixNs = nowNs;
                if (e.codec != nullptr) {
                    AMediaCodec_stop(e.codec);
                    AMediaCodec_delete(e.codec);
                    e.codec = nullptr;
                    noteEncSoft(ch, false);
                }
                if (!g_fmp4Enabled && e.fp == nullptr && !e.path.empty()) {
                    e.fp = fopen(e.path.c_str(), "ab");
                    if (e.fp != nullptr) fchmod(fileno(e.fp), 0666);
                }
                if (e.codec == nullptr) {
                    // ② 软编上限：已经到顶了，这一路先不录（宁少一路，也别把整机拖到卡死），30 秒后再试
                    if (g_encSoftCount.load() >= kMaxSoftChannels && nowNs < e.softRetryAfterNs) {
                        continue;
                    }
                    ALOGW("dashcamd: channel %d (re)starting encoder", ch);
                    openCodec(e);
                    e.lastOutNs = 0;  // 重新计时，等它真正出流
                    if (e.codec != nullptr && g_encSoft[ch].load()) {
                        // ① 掉到软编：先整体复位一次（关全部 + 重启 vendor.media.omx + 全开），
                        // 通常这一下就能把硬编拿回来；复位里已经把 4 路都重开过。
                        const bool allHw = recoverHwEncoders("channel fell back to software encoder");
                        if (!allHw && g_encSoftCount.load() > kMaxSoftChannels) {
                            // ② 复位也拿不到硬编，且已经超过软编上限：关掉这一路，30 秒后再试
                            if (e.codec != nullptr) {
                                AMediaCodec_stop(e.codec);
                                AMediaCodec_delete(e.codec);
                                e.codec = nullptr;
                                noteEncSoft(ch, false);
                            }
                            e.softRetryAfterNs = nowNs + 30LL * 1000000000LL;
                            ALOGW("dashcamd: channel %d 软编超上限（%d 路），暂停这一路录制",
                                  ch, kMaxSoftChannels);
                            continue;
                        }
                    }
                }
                fileOk = g_fmp4Enabled ? true : (e.fp != nullptr);
            }
            if (e.codec == nullptr || (!g_fmp4Enabled && !fileOk)) continue;
            // I 帧时编码器最忙：20ms 内很可能拿不到输入缓冲，原来就直接丢一帧，
            // 结果每个关键帧都少一帧（文件里出现 80ms 的空洞，播放"一顿一顿"）。
            // 这里最多等 3×40ms，几乎总能等到；真等不到才丢。
            ssize_t idx = -1;
            for (int tryI = 0; tryI < 3 && idx < 0; tryI++) {
                idx = AMediaCodec_dequeueInputBuffer(e.codec, 40000);
            }
            if (idx < 0) { g_dropped.fetch_add(1); continue; }
            size_t cap = 0;
            uint8_t* in = AMediaCodec_getInputBuffer(e.codec, (size_t)idx, &cap);
            if (in == nullptr || cap < CH_FRAME_BYTES) {
                AMediaCodec_queueInputBuffer(e.codec, (size_t)idx, 0, 0, ptsUs, 0);
                continue;
            }
            int64_t cvt0 = monoNs();
            convertChannel(frame, ch, in);
            e.fed++;
            if (g_watermark.load() && g_wm[ch] != nullptr) {
                g_wm[ch]->draw(in, CH_W, CH_H);  // NV12 的 Y 平面
            }
            g_cvtNs.fetch_add(monoNs() - cvt0);
            AMediaCodec_queueInputBuffer(e.codec, (size_t)idx, 0, CH_FRAME_BYTES, ptsUs, 0);
            e.frames++;
            drainOutput(e);
        }

        // 这一帧处理完，归还槽位
        {
            std::lock_guard<std::mutex> sl(g_slotMu);
            g_freeSlots.push_back(qf.slot);
        }
        {
            static int64_t lastStat = 0;
            static uint64_t nFrames = 0;
            static int64_t sumCvt = 0, sumAll = 0;
            nFrames++;
            sumCvt += g_cvtNs.exchange(0);
            sumAll += monoNs() - frameT0;
            if (monoNs() - lastStat > 5000000000LL && nFrames > 0) {
                lastStat = monoNs();
                ALOGI("dashcamd: stat %llu frames, avg frame %lldms, convert %lldms, q=%zu",
                      (unsigned long long)nFrames,
                      (long long)(sumAll / (int64_t)nFrames / 1000000),
                      (long long)(sumCvt / (int64_t)nFrames / 1000000),
                      (size_t)0);
                nFrames = 0;
                sumCvt = 0;
                sumAll = 0;
            }
        }
        int64_t heldMs = (monoNs() - qf.enqueueNs) / 1000000;
        if (heldMs > 300) {
            static int64_t lastHoldWarn = 0;
            if (monoNs() - lastHoldWarn > 5000000000LL) {
                lastHoldWarn = monoNs();
                ALOGW("dashcamd: frame held %lldms before return", (long long)heldMs);
            }
        }
        } catch (const std::exception& ex) {
            ALOGE("dashcamd: encode loop exception: %s（已吞掉，继续运行）", ex.what());
            usleep(200 * 1000);
        } catch (...) {
            ALOGE("dashcamd: encode loop unknown exception（已吞掉，继续运行）");
            usleep(200 * 1000);
        }
    }
}

// 启动自检：把右路 LUT 建一遍，打印耗时和几个采样点（和 calib/rectify.py 对数值）。
// 只在 blind_view != 0 时跑一次；失败不影响录制。
static void blindLutSelfTest() {
    if (g_blindView.load() == 0) return;
    if (!parseFisheyeCalib(kLensPath)) return;
    int64_t t0 = monoNs();
    if (!buildBlindLut(1, 760, 475, g_blindView.load(),
                       g_blindYawR.load(), g_blindPitch.load(), g_blindRollR.load())) return;
    int64_t ms = (monoNs() - t0) / 1000000;
    int w = g_lut[1].w, h = g_lut[1].h;
    auto at = [&](int x, int y) {
        size_t i = (size_t)y * w + x;
        return std::make_pair((int)g_lut[1].mx[i], (int)g_lut[1].my[i]);
    };
    auto c = at(w / 2, h / 2), tl = at(0, 0), br = at(w - 1, h - 1);
    ALOGI("dashcamd: blind LUT selftest %dx%d view=%d yaw=%d pitch=%d %lldms "
          "center=(%d,%d) tl=(%d,%d) br=(%d,%d) [1/4px]",
          w, h, g_blindView.load(), g_blindYawR.load(), g_blindPitch.load(), (long long)ms,
          c.first, c.second, tl.first, tl.second, br.first, br.second);
    g_lut[1].mx.clear();   // 不占用运行时内存，真正用之前会重建
    g_lut[1].my.clear();
}


// 全新安装（一份配置文件都没有）时：有 U 盘就默认录到 U 盘，不要一上来写手机存储
static void initFreshStorageDefault() {
    const char* paths[3] = {
            "/data/media/0/Android/data/com.dashcam.viewer/files/settings_app.conf",
            "/data/local/tmp/dashcam.conf",
            "/data/vendor/dashcam/dashcam.conf",
    };
    for (const char* p : paths) {
        if (access(p, F_OK) == 0) return;   // 有配置：按配置走
    }
    if (findUsbMount().empty()) return;
    // 只改偏好；真正的目录切换由调用方在 g_internalDir 确定之后做
    g_storagePref = "usb";
    ALOGI("dashcamd: fresh install -> prefer USB storage");
}

// ---- 单线程调度器 -----------------------------------------------------------
// 以前是 6 个线程各自 sleep(固定节拍)：power/screen/heartbeat/health/cpu/cleanup。
// 每个线程的定时器都会把 SoC 叫醒一次，空闲时加起来约每秒 1 次 —— 对"停车要能睡"是硬伤。
// 现在合成一个线程：先算"最近一个到期任务"再睡，醒来把到期任务跑完。
// 每个任务只声明"最大陈旧时间"（active/idle 两档），空闲时整体约 0.1 次/秒。
struct SchedTask {
    const char* name;
    void (*fn)();
    int activeMs;
    int idleMs;
    int64_t lastNs;
};

static SchedTask g_tasks[] = {
        {"power", powerOffTick, 1000, 10000, 0},
        {"screen", screenStateTick, 5000, 15000, 0},
        {"heartbeat", heartbeatTick, 500, 10000, 0},
        {"health", healthTick, 5000, 30000, 0},
        {"cpu", cpuSampleTick, 2000, 30000, 0},
        {"cleanup", cleanupTick, 200, 10000, 0},
};

static void schedulerLoop() {
    setThreadName("sched");
    nice(19);
    const int n = (int)(sizeof(g_tasks) / sizeof(g_tasks[0]));
    while (g_running.load()) {
        const int64_t now = monoNs();
        int64_t nextDue = INT64_MAX;
        for (int i = 0; i < n; i++) {
            SchedTask& t = g_tasks[i];
            const int64_t interval = (int64_t)(recIdle() ? t.idleMs : t.activeMs) * 1000000LL;
            if (t.lastNs == 0) t.lastNs = now;
            if (now - t.lastNs >= interval) {
                t.lastNs = now;
                t.fn();
            }
            const int64_t due = t.lastNs + interval;
            if (due < nextDue) nextDue = due;
        }
        int64_t waitNs = nextDue - monoNs();
        if (waitNs < 1000000LL) waitNs = 1000000LL;
        usleep((useconds_t)(waitNs / 1000));
    }
}

int main(int argc, char** argv) {
    signal(SIGPIPE, SIG_IGN);   // 客户端中断下载时不要杀掉进程
    std::string cameraId = "avm";
    for (int i = 1; i < argc; i++) {
        if (strncmp(argv[i], "--dir=", 6) == 0) g_dir = argv[i] + 6;
        else if (strncmp(argv[i], "--seg=", 6) == 0) g_segSec = atoi(argv[i] + 6);
        else if (strncmp(argv[i], "--max-mb=", 9) == 0) g_maxBytes = atoll(argv[i] + 9) * 1024 * 1024;
        else if (strncmp(argv[i], "--bitrate=", 10) == 0) g_bitrate = atoi(argv[i] + 10);
        else if (strncmp(argv[i], "--watermark=", 12) == 0) g_watermark.store(atoi(argv[i] + 12) != 0);
        else if (strncmp(argv[i], "--camera=", 9) == 0) cameraId = argv[i] + 9;
    }
    blindLutSelfTest();
    initFreshStorageDefault();

    // 单实例：HAL 重启或 init 重复拉起时，后来的直接退出
    int lockFd = -1;
    {
        std::vector<std::string> cands = {
                "/data/local/tmp/dashcamd.lock",
                g_dir + "/.lock",
                "/data/vendor/dashcam/lock",
        };
        for (const auto& c : cands) {
            int fd2 = open(c.c_str(), O_CREAT | O_RDWR, 0666);
            if (fd2 < 0) continue;
            if (flock(fd2, LOCK_EX | LOCK_NB) != 0) {
                ALOGI("dashcamd: another instance is running (lock=%s), exiting", c.c_str());
                return 0;
            }
            // 关键：锁 fd 必须 CLOEXEC。否则 popen/setsid 拉起的子进程（飞书机器人、cmd、dumpsys…）
            // 会继承这个 fd，daemon 死了锁还被它们占着，daemon 就再也起不来（2026-11-21 实车踩到）。
            fcntl(fd2, F_SETFD, FD_CLOEXEC);
            lockFd = fd2;
            break;
        }
        if (lockFd < 0) {
            ALOGW("dashcamd: no writable lock file, single-instance guard disabled");
        }
    }

    g_legacyH264 = (access("/data/local/tmp/dashcam_legacy_h264", F_OK) == 0);
    g_fmp4Enabled = !g_legacyH264;
    ALOGI("dashcamd: fmp4 enabled=%d legacy_h264=%d", (int)g_fmp4Enabled, (int)g_legacyH264);
    ALOGI("dashcamd: dir=%s seg=%d max=%lldMB camera=%s", g_dir.c_str(), g_segSec,
          g_maxBytes / (1024 * 1024), cameraId.c_str());

    configureRpcThreadpool(4, true);

    // 代理上报监听必须在"等厂商 360 就绪"之前启动，否则等待期间收不到上报
    std::thread evsStateTh(evsStateLoop);
    evsStateTh.detach();

    std::thread viTh(vehicleInfoLoop);
    viTh.detach();
    std::thread tetherTh(autoTetherLoop);
    tetherTh.detach();

    // 对外服务先起：开机等待/开相机期间，飞书、App 的 /status、补盲、预览已经可用
    // （相机没开时它们返回"未录制"，但不会连不上）
    std::thread http(httpServerLoop);
    http.detach();
    std::thread expJanitor(expJanitorLoop);
    expJanitor.detach();
    std::thread preview(previewServerLoop);
    std::thread live(liveServerLoop);
    preview.detach();
    live.detach();
    std::thread blindCtl(blindCtlLoop);
    std::thread codecwd(codecWatchdog);
    std::thread evtTh(evtLoop);
    std::thread schedTh(schedulerLoop);
    std::thread storageWd(storageWatchLoop);
    storageWd.detach();
    schedTh.detach();

    // 开机自启时 EVS HAL 可能还没起来（懒加载），最多等 60 秒
    for (int i = 0; i < 60; i++) {
        if (evsEnumerator() != nullptr) break;
        if (i % 5 == 0) ALOGI("dashcamd: waiting for EVS service (%ds)", i);
        sleep(1);
    }
    if (evsEnumerator() == nullptr) {
        ALOGE("dashcamd: EVS service not available after 60s");
        return 2;
    }
    // 刚开机时厂商的 360 栈还没初始化完，我们抢先 openCamera 会让它的渲染引擎卡住。
    // 等系统启动完成后再多等几秒，让 360 先起来（最多等 90 秒，超时照常启动）。
    for (int i = 0; i < 90; i++) {
        FILE* f = popen("getprop sys.boot_completed 2>/dev/null", "r");
        char v[8] = {0};
        if (f != nullptr) {
            if (fgets(v, sizeof(v), f) == nullptr) v[0] = 0;
            pclose(f);
        }
        if (v[0] == '1') break;
        if (i % 10 == 0) ALOGI("dashcamd: waiting for boot_completed (%ds)", i);
        sleep(1);
    }
    // 刚开机：先让 UI 把第一帧画出来再开编码。
    // 实测（2026-11-21）：dashcamd 常驻 CPU ≈ 116%（4 路软编），开机时和百度导航(105%)、
    // SystemUI(35%)、launcher 抢 CPU，桌面第一帧被拖到开机后 37 秒。等开场动画结束再开编，
    // 把这段 CPU 让给 UI（最多等 20 秒，超时照常启动，不影响录制）。
    {
        double up = 0;
        FILE* uf = fopen("/proc/uptime", "r");
        if (uf != nullptr) {
            if (fscanf(uf, "%lf", &up) != 1) up = 9999;
            fclose(uf);
        }
        // 冷启动不要和桌面抢 CPU。注意：不能用 dumpsys window 轮询 ——
        // 一次 dumpsys 就要几十~几百毫秒 system_server CPU，开机时每 500ms 轮询一次会把整个系统拖慢
        // （2026-11-21 实测：轮询把 60 秒的上限拖成 2~4 分钟）。这里只查一个属性（getprop，几毫秒）。
        if (up < 120.0) {
            // 结论（2026-11-21 抓栈验证）：桌面首帧要等厂商 launcher 的导航 widget 插件就绪，
            // 实测开机后 35~40 秒才出来（恢复原厂也一样）。所以编码启动统一放到 uptime>=42 秒，
            // 彻底避开桌面首帧窗口；service.bootanim.exit 翻转可以提前结束等待。
            // 让路时间已收短：实测桌面慢是厂商 bootanimation 自己跑了 129 秒（已与我们无关），
            // 而四路编码在开机期间并不是瓶颈（关掉编码桌面一样慢）。现在只要等开场动画结束
            // （或 12 秒）再让 3 秒就开录，开机后 ~15 秒就能开始录。
            bool waited = false;
            for (int i = 0; i < 60 && g_running.load(); i++) {
                double nowUp = 0;
                FILE* u2 = fopen("/proc/uptime", "r");
                if (u2 != nullptr) { if (fscanf(u2, "%lf", &nowUp) != 1) nowUp = 9999; fclose(u2); }
                if (nowUp >= 30.0) break;
                if (nowUp >= 12.0) {
                    std::string ex = runCmd("getprop service.bootanim.exit 2>/dev/null");
                    if (ex.find('1') != std::string::npos) break;
                }
                if (!waited) { ALOGI("dashcamd: 开机让路中（最多 30s），当前 %.0fs", nowUp); waited = true; }
                usleep(500 * 1000);
            }
            for (int i = 0; i < 6 && g_running.load(); i++) usleep(500 * 1000);   // 再让 3 秒
            ALOGI("dashcamd: 开机让路结束，开始开相机/编码");
        }
    }

    // 只在"刚开机"时才等桌面起来（厂商 360 栈初始化完），
    // 服务重启/手动拉起时直接开，否则每次重启都要白等一两分钟。
    double uptimeSec = 0;
    {
        FILE* uf = fopen("/proc/uptime", "r");
        if (uf != nullptr) {
            if (fscanf(uf, "%lf", &uptimeSec) != 1) uptimeSec = 9999;
            fclose(uf);
        }
    }
    if (uptimeSec < 600) {
        ALOGI("dashcamd: cold boot, waiting for vendor 360 stack");
        waitVendorUiReady(40, "cold boot");
    } else {
        ALOGI("dashcamd: uptime %.0fs (resume/restart)", uptimeSec);
        waitVendorUiReady(15, "resume/restart");
    }
#ifdef HAVE_VHAL
    g_vhal = IVehicle::getService();
    ALOGI("dashcamd: vhal client %s", g_vhal != nullptr ? "connected" : "unavailable");
    if (g_vhal != nullptr) {
        vhalSubscribe();          // 先订阅：后面等倒挡时能收到实时推送
        int32_t probe = 0;
        bool okTurn = vhalGetInt32(0x2970024d, 0, probe);
        ALOGI("dashcamd: vhal probe turn: ok=%d val=%d status=%d", okTurn ? 1 : 0, probe, g_vhalLastStatus);
        int32_t pm = -1;
        if (vhalGetInt32(0x2970014a, 0, pm)) {
            g_powerMode.store(pm);
            ALOGI("dashcamd: power mode initial %d", pm);
        }
        int32_t gear = 0;
        bool okGear = vhalGetInt32(0x11400401, 0, gear);
        ALOGI("dashcamd: vhal probe gear: ok=%d val=%d status=%d", okGear ? 1 : 0, gear, g_vhalLastStatus);
        // 正在倒挡就先别抢相机：让厂商的倒车影像先起来（最多等 60 秒）
        if (okGear) g_gearValue.store(gear);
    }
#endif
    ALOGI("dashcamd: opening camera now");

    // 开机时厂商 360 / 倒车影像可能正占着相机：失败就退避重试，不要直接退出
    // 给代理一个可识别的标签：代理据此知道"这个客户端是我们自己"，
    // 不需要读 /proc/<pid>/comm（省掉权限问题）。没有代理时自动退回原 id。
    std::string tagId = cameraId + "@dashcam";
    bool tagWorks = false;
    {
        android::sp<IEvsEnumerator> en = evsEnumerator();
        auto probeRet = en->openCamera(android::hardware::hidl_string(tagId));
        android::sp<IEvsCamera> probe = probeRet.isOk() ? probeRet.withDefault(nullptr) : nullptr;
        if (probe != nullptr) {
            tagWorks = true;
            closeCameraChecked(en, probe);
            ALOGI("dashcamd: proxy supports @dashcam tag");
        } else {
            ALOGI("dashcamd: no proxy tag support, using camera id '%s'", cameraId.c_str());
        }
    }
    std::string openId = tagWorks ? tagId : cameraId;

    android::sp<IEvsCamera> camera;
    for (int attempt = 0; attempt < 30; attempt++) {
        android::sp<IEvsEnumerator> en = evsEnumerator();
        if (en == nullptr) {
            evsReconnect("openCamera: no enumerator");
            sleep(2);
            continue;
        }
        auto ret = en->openCamera(android::hardware::hidl_string(openId));
        camera = ret.isOk() ? ret.withDefault(nullptr) : nullptr;
        if (camera != nullptr) {
            watchCameraDeath(camera);
            break;
        }
        if (!ret.isOk()) evsReconnect("openCamera transport error");
        if (attempt % 5 == 0) {
            ALOGW("dashcamd: openCamera(%s) failed (attempt %d), retry every 2s",
                  cameraId.c_str(), attempt + 1);
        }
        sleep(2);
    }
    if (camera == nullptr) {
        ALOGE("dashcamd: openCamera(%s) failed after 60s, keep going (supervisor will retry)",
              cameraId.c_str());
    }

    // 有些车机的 HAL 域写不了 /data/media/0，先确认可写再定目录
    g_dir = pickWritableDataDir(g_dir);
    g_internalDir = g_dir;
    g_confPath = g_internalDir + "/settings.conf";
    // 全新安装且插着 U 盘：默认录到 U 盘（必须在 g_internalDir 定下来之后切）
    if (g_storagePref == "usb") {
        bool fb = false;
        std::string d = resolveDir("usb", &fb);
        if (!fb && !d.empty()) {
            g_dir = d;
            ALOGI("dashcamd: fresh install -> recording to USB %s", g_dir.c_str());
            // 同步写进配置：否则 App 设置页读不到，会显示"内置存储"
            setAppSetting("storage", "usb");
        } else {
            g_storagePref = "internal";
        }
    }
    g_emergDir = emergDirFor(g_dir);

    // App 重装后 UID 变化，预建一个所有人可写的设置文件，避免 App 写不进去
    {
        mkdir(g_internalDir.c_str(), 0777);
        std::string appConf = g_internalDir + "/settings_app.conf";
        if (access(appConf.c_str(), F_OK) != 0) {
            FILE* f = fopen(appConf.c_str(), "w");
            if (f != nullptr) fclose(f);
        }
        chmod(appConf.c_str(), 0666);
    }

    // 手动模式：每次开机都从"未录制"开始。
    // 注意：必须先 loadSettings() 把 rec_mode 读进来，否则此时 g_recMode 还是默认 0，
    // 这段会被跳过 → 上次留下的 rec_on 标记没清 → 手动模式开机照样自动录。
    loadSettings();

    if (!g_recOnPath.empty() && g_recMode.load() == 1) {
        unlink(g_recOnPath.c_str());
        ALOGI("dashcamd: manual mode -> start paused (cleared %s)", g_recOnPath.c_str());
    }

    static const char* kLabels[NCH] = {"REAR", "RIGHT", "LEFT", "FRONT"};
    for (int i = 0; i < NCH; i++) g_wm[i].reset(new Watermark(kLabels[i]));

    // 开机早期 /sdcard 可能还没挂好，最多重试 60 秒
    for (int i = 0; i < 60; i++) {
        ensureDir();
        std::string probe = g_dir + "/.wtest";
        FILE* tf = fopen(probe.c_str(), "wb");
        if (tf != nullptr) {
            fclose(tf);
            unlink(probe.c_str());
            break;
        }
        if (i % 5 == 0) ALOGW("dashcamd: %s not writable yet (%d): %s", g_dir.c_str(), i, strerror(errno));
        sleep(1);
    }
    writeDefaultSettings();

    // 开机首次取流：如果 8 秒内一帧都收不到，说明相机被厂商倒车/360 占着，
    // 先放手再重来（此时还没开段，不会丢录像），最多重试 4 次。
    android::sp<Sink> sink = new Sink();
    sink->setCamera(camera);
    for (int attempt = 0; camera != nullptr; attempt++) {
        auto r = camera->startVideoStream(sink);
        if (!r.isOk() || (int)r.withDefault(EvsResult::UNDERLYING_SERVICE_ERROR) != (int)EvsResult::OK) {
            ALOGW("dashcamd: startVideoStream failed (attempt %d)", attempt + 1);
        } else {
            int64_t t0 = monoNs();
            while (monoNs() - t0 < 8000000000LL && g_totalFrames.load() == 0) usleep(100000);
            if (g_totalFrames.load() > 0) {
                ALOGI("dashcamd: first frame after %lldms", (long long)((monoNs() - t0) / 1000000));
                break;
            }
            ALOGW("dashcamd: no frame in 8s, releasing camera and retrying (attempt %d)", attempt + 1);
            stopStreamChecked(camera);
        }
        // 车没上电 / 倒车影像占着相机时会一直失败：退避重试，别退出（退出就再也不录了）
        int waitSec = std::min(30, 5 * (attempt + 1));
        if (attempt % 6 == 5) ALOGW("dashcamd: camera still unavailable, keep retrying (wait %ds)", waitSec);
        sleep(waitSec);
        // 关键：重开之前必须把旧句柄还回去，否则相机会句柄泄漏、再也分配不到
        if (camera != nullptr) {
            closeCameraChecked(evsEnumerator(), camera);
            camera = nullptr;
        }
        if (android::sp<IEvsEnumerator> en = evsEnumerator()) {
            auto ret2 = en->openCamera(android::hardware::hidl_string(openId));
            camera = ret2.isOk() ? ret2.withDefault(nullptr) : nullptr;
        }
        if (camera == nullptr) {
            evsReconnect("reopen after stream failure");
            ALOGW("dashcamd: reopen failed (attempt %d)", attempt + 1);
            break;   // 交给监视线程继续重试，避免在这里空指针
        }
        sink->setCamera(camera);
    }
    openSegment();
    std::thread turn(turnSignalLoop);
    turn.detach();
    std::thread sensor([] { sensorThread(nullptr); });
    sensor.detach();
    // 相机监视线程：画面中断时自己重开相机（不重启 EVS 服务）
    //  - 锁车待机唤醒后先让 25 秒，避开厂商 360 / 倒车影像初始化
    //  - 倒挡（gear=2）期间不动相机
    // 注意：不要按值捕获 enumerator —— HAL 重启后旧 proxy 就废了，
    // 每次开相机都必须用 evsEnumerator() 取当前句柄（必要时会重新 getService）。
    std::thread camWatch([&camera, sink, openId]() {
        while (g_running.load()) {
            // 相机没开时用 1 秒的小步长重试；正常运行时 3 秒巡检一次就够了。
            // 用条件变量等，HAL 死掉时能立刻醒（sleep 会白等满 3 秒）。
            {
                std::unique_lock<std::mutex> lk(g_camDeathMu);
                g_camDeathCv.wait_for(lk, std::chrono::seconds(camera == nullptr ? 1 : 3),
                                      [] { return g_camDied.load(); });
            }
            // HAL 进程死了（下电/上电、HAL 重启）：立刻丢弃旧句柄，下一轮重开，
            // 不用等 25 秒帧超时。
            if (g_camDied.exchange(false)) {
                ALOGW("dashcamd: EVS camera died, reopening immediately");
                if (camera != nullptr) {
                    stopStreamChecked(camera);
                    closeCameraChecked(evsEnumerator(), camera);
                    camera = nullptr;
                }
                sink->setCamera(nullptr);
                evsReconnect("camera died");
                g_lastFrameNs.store(monoNs());
                continue;
            }
            // 熄屏：把相机关掉，让厂商 360/倒车影像独占
            if (!g_camWanted.load()) {
                if (camera != nullptr) {
                    ALOGI("dashcamd: releasing camera (g_camWanted=false: power off)");
                    stopStreamChecked(camera);
                    closeCameraChecked(evsEnumerator(), camera);
                    camera = nullptr;
                    sink->setCamera(nullptr);
                }
                continue;
            }
            // 需要相机但当前没有：先确认厂商 360 已经把界面拉起来了，再开相机
            if (camera == nullptr) {
                bool uiReady = waitVendorUiReady(20, "screen on");
                ALOGI("dashcamd: screen on, vendor ui ready=%d, opening camera", uiReady ? 1 : 0);
                android::sp<IEvsEnumerator> en = evsEnumerator();
                if (en == nullptr) {
                    evsReconnect("screen on: no enumerator");
                    sleep(2);
                    continue;
                }
                auto ret = en->openCamera(android::hardware::hidl_string(openId));
                android::sp<IEvsCamera> c = ret.isOk() ? ret.withDefault(nullptr) : nullptr;
                if (c == nullptr) {
                    evsReconnect("screen on: openCamera failed");
                    sleep(2);
                    continue;
                }
                auto r3 = c->startVideoStream(sink);
                if (!r3.isOk() ||
                    (int)r3.withDefault(EvsResult::UNDERLYING_SERVICE_ERROR) != (int)EvsResult::OK) {
                    ALOGW("dashcamd: startVideoStream failed after screen on, retry later");
                    stopStreamChecked(c);
                    closeCameraChecked(en, c);
                    evsReconnect("screen on: startVideoStream failed");
                    sleep(3);
                    continue;
                }
                camera = c;
                sink->setCamera(c);
                watchCameraDeath(c);
                g_lastFrameNs.store(monoNs());
                ALOGI("dashcamd: camera reopened (screen on), stream started");
                continue;
            }
            int64_t idleMs = (monoNs() - g_lastFrameNs.load()) / 1000000;
            if (idleMs < 25000) continue;   // 25 秒没画面才动相机（给厂商倒车影像留足时间）
            int64_t nowMs = monoNs() / 1000000;
            if (nowMs < g_wakeHoldoffUntilMs.load()) continue;
            ALOGW("dashcamd: no frames for %llds, reopening camera", (long long)(idleMs / 1000));
            // 开机时相机没就绪（一帧都没有）时，光重开相机不够 ——
            // 厂商 HAL 进程内的 GMSL 初始化不会重跑，必须重启 HAL 进程。
            // 只在"从未出过帧"时做，且 10 分钟内最多一次，避免反复打断 360。
            static int64_t lastHalKick = 0;
            if (g_totalFrames.load() == 0 && monoNs() - lastHalKick > 600LL * 1000000000LL) {
                lastHalKick = monoNs();
                ALOGW("dashcamd: zero frames since boot -> restart EVS HAL to re-init GMSL");
                ctl().restartEngine();
                sleep(6);
            }
            waitVendorUiReady(10, "stall reopen");
            stopStreamChecked(camera);
            closeCameraChecked(evsEnumerator(), camera);
            camera = nullptr;
            sink->setCamera(nullptr);
            sleep(3);
            android::sp<IEvsEnumerator> en = evsEnumerator();
            if (en == nullptr) {
                // HAL 很可能被外部重启过（下电/熄屏切换）：重新拿服务句柄
                evsReconnect("stall reopen: no enumerator");
                sleep(5);
                continue;
            }
            auto ret = en->openCamera(android::hardware::hidl_string(openId));
            android::sp<IEvsCamera> c = ret.isOk() ? ret.withDefault(nullptr) : nullptr;
            if (c == nullptr) {
                evsReconnect("stall reopen: openCamera failed");
                ALOGW("dashcamd: reopen failed, will retry");
                sleep(5);
                continue;
            }
            auto r2 = c->startVideoStream(sink);
            if (!r2.isOk() ||
                (int)r2.withDefault(EvsResult::UNDERLYING_SERVICE_ERROR) != (int)EvsResult::OK) {
                ALOGW("dashcamd: restart stream after reopen failed");
                stopStreamChecked(c);
                closeCameraChecked(en, c);
                evsReconnect("stall reopen: startVideoStream failed");
                sleep(3);
                continue;
            }
            camera = c;
            sink->setCamera(c);
            watchCameraDeath(c);
            g_lastFrameNs.store(monoNs());
            ALOGI("dashcamd: camera reopened, waiting for frames");
        }
    });
    camWatch.detach();

    // 预分配 4 个帧槽位（8.19MB/个），避免运行中 malloc 大块内存
    {
        g_slotSize = (size_t)CAM_W * CAM_H * 2;
        for (int i = 0; i < SLOTS; i++) {
            g_slotBuf[i] = (uint8_t*)malloc(g_slotSize);
            if (g_slotBuf[i] == nullptr) ALOGE("dashcamd: slot %d alloc failed", i);
        }
    }

    std::thread encoderThread(encodeLoop);
    ALOGI("dashcamd: recording started");

    android::hardware::joinRpcThreadpool();
    g_running.store(false);
    g_qcv.notify_all();
    encoderThread.join();
    return 0;
}
