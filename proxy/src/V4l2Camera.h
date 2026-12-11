// V4l2Camera.h — 自己直采 /dev/video6cif 并实现 IEvsCamera（standalone 引擎的后端）
//
// 协议照抄 EVS HAL：ion CMA 分配 → S_FMT(208B MPLANE) → REQBUFS(DMABUF)
// → QBUF(ion fd) → STREAMON → DQBUF → 以 BufferDesc(native_handle=ion fd) 下发。
#pragma once

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <vector>

#include <android/hardware/automotive/evs/1.0/IEvsCamera.h>
#include <android/hardware/automotive/evs/1.0/IEvsCameraStream.h>
#include <hidl/Status.h>

#include "PreviewShare.h"
#include "BlindShare.h"

namespace evsproxy {

using android::hardware::Return;
using android::hardware::Void;
using android::hardware::automotive::evs::V1_0::BufferDesc;
using android::hardware::automotive::evs::V1_0::CameraDesc;
using android::hardware::automotive::evs::V1_0::EvsResult;
using android::hardware::automotive::evs::V1_0::IEvsCamera;
using android::hardware::automotive::evs::V1_0::IEvsCameraStream;

class V4l2Camera : public IEvsCamera {
  public:
    V4l2Camera();
    ~V4l2Camera() override;

    bool open(const std::string& dev = "/dev/video6cif");
    void close();

    // 只重开采集流：停线程 → STREAMOFF → 空闲 buffer 重新入队 → STREAMON → 起线程。
    // 不动 fd / ion buffer / 客户端句柄，断流约 1 秒。
    // 返回 false 表示"试过了但流没恢复"（STREAMON 失败/相机没打开），
    // 调用方据此决定要不要退到重开相机；成功时和旧实现行为一致。
    bool restartCapture();

    // IEvsCamera
    Return<void> getCameraInfo(getCameraInfo_cb cb) override;
    Return<EvsResult> setMaxFramesInFlight(uint32_t bufferCount) override;
    Return<EvsResult> startVideoStream(const android::sp<IEvsCameraStream>& stream) override;
    Return<void> doneWithFrame(const BufferDesc& buffer) override;
    Return<void> stopVideoStream() override;
    Return<int32_t> getExtendedInfo(uint32_t opaqueIdentifier) override;
    Return<EvsResult> setExtendedInfo(uint32_t opaqueIdentifier, int32_t opaqueValue) override;

  private:
    void captureLoop();
    void deliverOne(int idx, uint32_t seq, int64_t tsUs);

    int fd_ = -1;
    int ionFd_ = -1;
    std::vector<int> ionFds_;
    std::vector<void*> maps_;
    std::vector<uint32_t> lens_;
    std::vector<bool> free_;
    uint32_t width_ = 1280, height_ = 3200, stride_ = 2560;
    uint32_t sizeImage_ = 0;
    uint32_t nBuf_ = 8;              // 实际入队的 buffer 数（驱动可能限量）
    uint32_t nextBufferId_ = 1;

    std::mutex mu_;
    std::condition_variable cv_;
    android::sp<IEvsCameraStream> stream_;
    std::thread worker_;
    std::atomic<bool> running_{false};
    uint64_t frameSeq_ = 0;
    uint64_t poolLogCounter_ = 0;
    // bufferId -> v4l2 index
    std::vector<std::pair<uint32_t, int>> inFlight_;
    PreviewShare share_;
    BlindShare blind_;
};

}  // namespace evsproxy
