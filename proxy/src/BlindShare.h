// BlindShare.h — 引擎侧补盲流：从全景帧裁左/右两路，限速 12fps，
// 按 protocols/blind_proto.json 的帧头走 abstract socket 直给 App。
// 这样补盲完全不经过录制进程（dashcamd），录制链路零干扰。
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>
#include <vector>

#include "blind_proto.h"   // 帧头唯一来源：protocols/blind_proto.json 生成

namespace evsproxy {

// 帧头字段/常量都在生成的 blind_proto.h 里；这里只保留引擎侧的短名字。
using BlindHeader = blindproto::Header;

class BlindShare {
  public:
    static constexpr int kPaneW = 760;              // 每路输出宽
    static constexpr int kPaneH = 475;
    static constexpr int kFps = 25;   // 补盲帧率：跟摄像头同频（限速间隔要小于 40ms，否则会隔帧丢）
    static constexpr const char* kSocket = "dashcam_blind_e";
    static constexpr const char* kCtlSocket = "dashcam_blind_ctl";   // daemon 推送转向状态

    BlindShare();
    ~BlindShare();

    void start();
    void stop();

    /** 采集线程每帧调用（内部限速 + 只拷左/右两路通道） */
    void submit(const uint8_t* panorama, uint32_t strideBytes, int64_t ptsUs);

  private:
    void acceptLoop();
    void ctlAcceptLoop();
    void workerLoop();
    void startClientWatch();
    void dropClient(const char* why);

    std::atomic<bool> running_{false};
    std::atomic<int> client_{-1};
    int srv_ = -1;
    int ctlSrv_ = -1;
    std::atomic<int> side_{0};          // 0=无 1=左 2=右 3=左右
    std::atomic<int64_t> lastCtlNs_{0};
    std::thread accept_;
    std::thread ctlAccept_;
    std::thread worker_;
    std::thread watch_;

    std::mutex pendMu_;
    std::condition_variable pendCv_;
    std::vector<uint8_t> pend_;   // 左+右两路 YUYV
    bool hasPending_ = false;

    std::atomic<int64_t> lastSubmitNs_{0};
    int pendSide_ = 0;   // 受 pendMu_ 保护
    std::atomic<int64_t> lastHeartbeatNs_{0};
    std::atomic<uint32_t> seq_{0};
    std::atomic<uint64_t> framesSent_{0};
};

}  // namespace evsproxy
