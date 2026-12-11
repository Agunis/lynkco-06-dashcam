// PreviewShare.h — 引擎侧共享内存预览（给 App 零拷贝拿高清 2x2 马赛克）
//
// 协议：abstract socket "dashcam_preview_hd"
//   客户端连上后，引擎发一个 memfd（SCM_RIGHTS）
//   内存布局：[Header][slot0 RGBA][slot1 RGBA]
//   Header: magic, seq, slot, width, height, fps
//   App 轮询 Header，读当前 slot 即可（双缓冲，无锁）
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>
#include <vector>

namespace evsproxy {

struct PreviewHeader {
    uint32_t magic;
    uint32_t seq;      // seqlock：写前变奇数，写完变偶数
    uint32_t slot;     // 当前可读 slot（0/1）
    uint32_t width;
    uint32_t height;
    uint32_t fps;
    uint32_t reserved0;
    uint32_t reserved1;
    int64_t  ptsUs;    // 采集时间戳（单调时钟，微秒）
};

class PreviewShare {
  public:
    static constexpr uint32_t kMagic = 0x31504844;  // "DHP1"
    static constexpr int kW = 1280;   // 马赛克总尺寸（每格 640x400）
    static constexpr int kH = 800;

    PreviewShare();
    ~PreviewShare();

    void start();
    void stop();

    /** 每帧调用（内部限速到 ~8fps）；panorama 是 YUYV 行交错全景帧 */
    void submit(const uint8_t* panorama, uint32_t strideBytes, int64_t ptsUs);

  private:
    void acceptLoop();
    void startClientWatch();
    void workerLoop();
    void buildMosaic(const uint8_t* pano, uint32_t strideBytes, uint8_t* dst);

    int srv_ = -1;
    int memfd_ = -1;
    uint8_t* map_ = nullptr;
    size_t mapSize_ = 0;
    std::atomic<int> client_{-1};
    std::atomic<bool> running_{false};
    std::thread thread_;
    std::thread watchThread_;
    std::atomic<bool> watchRunning_{false};
    std::mutex mu_;
    // 合成放到独立线程：主线程只做一次 memcpy，避免占满采集线程把 360 的帧饿掉
    std::thread worker_;
    std::mutex pendMu_;
    std::condition_variable pendCv_;
    std::vector<uint8_t> panoPending_;
    int64_t ptsPending_ = 0;
    bool hasPending_ = false;
    int64_t lastSubmitNs_ = 0;
    uint32_t seq_ = 0;
    uint32_t slot_ = 0;
    int g_appUid = -1;
};

}  // namespace evsproxy
