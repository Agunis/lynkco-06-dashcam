// ProxyEnumerator.h — 对外就是 EVS HAL 本体（注册为 default）
#pragma once

#include <android/hardware/automotive/evs/1.0/IEvsEnumerator.h>

#include <map>
#include <memory>
#include <mutex>
#include <string>

#include "Backend.h"
#include "ProxyCamera.h"

namespace evsproxy {

class ProxyDisplay;

// 进程内「当前打开的后端相机」记账（实现在 ProxyEnumerator.cpp）。
// 厂商 HAL 是单消费者，但 getCameraList 有 3 个 id（avm/apa/rvc，同一物理源的不同视图），
// 厂商 360 可能在倒车等场景换 id —— 所以这里**只告警不拦截**：让"第二个相机 id"这件事
// 在日志里可见，而不是靠运气。真的要拦需要先在车上确认 360 到底会不会换 id。
bool admitBackendCamera(const std::string& cameraId);
// 打开失败时撤销记账（只撤销 cameraId 匹配的），避免日志里一直挂着没打开的相机。
void releaseBackendCameraClaim(const std::string& cameraId);

class ProxyEnumerator : public android::hardware::automotive::evs::V1_0::IEvsEnumerator {
  public:
    explicit ProxyEnumerator(std::unique_ptr<Backend> backend);
    ~ProxyEnumerator() override = default;

    android::hardware::Return<void> getCameraList(getCameraList_cb _hidl_cb) override;
    android::hardware::Return<android::sp<IEvsCamera>> openCamera(
        const android::hardware::hidl_string& cameraId) override;
    android::hardware::Return<void> closeCamera(const android::sp<IEvsCamera>& carCamera) override;
    android::hardware::Return<android::sp<IEvsDisplay>> openDisplay() override;
    android::hardware::Return<void> closeDisplay(const android::sp<IEvsDisplay>& display) override;
    android::hardware::Return<DisplayState> getDisplayState() override;

  private:
    std::unique_ptr<Backend> backend_;
    std::mutex mutex_;
    std::map<std::string, android::sp<CameraSession>> sessions_;
    std::vector<CameraDesc> descs_;
    android::sp<ProxyDisplay> display_;
};

}  // namespace evsproxy
