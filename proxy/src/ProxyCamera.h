// ProxyCamera.h — 每个客户端一个 IEvsCamera 实例，底层共享同一个后端相机
#pragma once

#include <android/hardware/automotive/evs/1.0/IEvsCamera.h>
#include <android/hardware/automotive/evs/1.0/IEvsCameraStream.h>

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "Backend.h"
#include "StreamHub.h"

namespace evsproxy {

using namespace android::hardware::automotive::evs::V1_0;

// 一个后端相机的会话：持有后端相机 + 后端流 + 广播器。
// 所有客户端共享它（厂商 HAL 只允许一个消费者）。
class CameraSession : public IEvsCameraStream {
  public:
    CameraSession(Backend* backend, std::string cameraId);
    ~CameraSession() override;

    // 打开后端相机（厂商 openCamera 会初始化 ISP/sensor，必须在客户端
    // getCameraInfo 之前完成，否则 evsrenderengine 会认为相机异常并反复重试）
    bool ensureCamera();
    bool start();  // 首个客户端：确保后端相机已开，然后开流
    void stop();   // 最后一个客户端离开：停流、关相机

    // 开机时序问题：硬件没就绪时开流会静默无帧，且不会自愈。
    // 看门狗检测到长时间没帧就重启后端流。
    void watchdogLoop();

    StreamHub* hub() { return &hub_; }

    // 后端相机对象（用于转发厂商扩展接口，如 getExtendedInfo 上报的 cameraInfo）
    android::sp<IEvsCamera> backendCamera() {
        std::lock_guard<std::mutex> lock(camMutex_);
        return backendCamera_;
    }

    // IEvsCameraStream（后端 -> 代理）
    android::hardware::Return<void> deliverFrame(const BufferDesc& buffer) override;

  private:
    // 领进程内单消费者令牌 + 开后端相机；调用方必须持 camMutex_。
    // 令牌拒绝时返回 nullptr（第二个 cameraId 会走到这里）。
    android::sp<IEvsCamera> acquireBackendCameraLocked();

    Backend* backend_;
    std::string cameraId_;
    std::mutex camMutex_;          // 只保护 backendCamera_ / started_
    bool started_ = false;
    android::sp<IEvsCamera> backendCamera_;
    std::atomic<int64_t> lastFrameNs_{0};
    std::atomic<int64_t> startedNs_{0};
    std::atomic<bool> alive_{true};
    std::thread watchdog_;
    StreamHub hub_;
};

class ProxyCamera : public IEvsCamera {
  public:
    ProxyCamera(android::sp<CameraSession> session, std::string clientTag,
                CameraDesc desc, bool isDashcam = false, int callerPid = -1);
    ~ProxyCamera() override = default;

    android::hardware::Return<void> getCameraInfo(getCameraInfo_cb _hidl_cb) override;
    android::hardware::Return<EvsResult> setMaxFramesInFlight(uint32_t bufferCount) override;
    android::hardware::Return<EvsResult> startVideoStream(
        const android::sp<IEvsCameraStream>& receiver) override;
    android::hardware::Return<void> doneWithFrame(const BufferDesc& buffer) override;
    android::hardware::Return<void> stopVideoStream() override;
    android::hardware::Return<int32_t> getExtendedInfo(uint32_t opaqueIdentifier) override;
    android::hardware::Return<EvsResult> setExtendedInfo(uint32_t opaqueIdentifier,
                                                         int32_t opaqueValue) override;

  private:
    android::sp<CameraSession> session_;
    std::string clientTag_;
    bool isDashcam_ = false;    // 这个客户端是不是我们自己的录制进程
    int callerPid_ = -1;        // 打开相机的进程
    CameraDesc desc_;
    android::sp<IEvsCameraStream> client_;
    bool streaming_ = false;
};

}  // namespace evsproxy
