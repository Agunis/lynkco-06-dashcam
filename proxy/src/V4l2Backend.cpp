// V4l2Backend.cpp — 直采后端：自己开 /dev/video6cif（不依赖厂商 HAL）
#include <log/log.h>

#include <memory>

#include "Backend.h"
#include "V4l2Camera.h"

namespace evsproxy {

class V4l2Backend : public Backend {
  public:
    bool init() override {
        cam_ = new V4l2Camera();
        if (!cam_->open()) {
            ALOGE("V4l2Backend: open camera failed");
            cam_.clear();
            return false;
        }
        ALOGI("V4l2Backend: camera opened");
        return true;
    }
    const char* name() const override { return "v4l2"; }

    std::vector<CameraDesc> cameraList() override {
        CameraDesc d{};
        d.cameraId = "avm";
        return {d};
    }

    android::sp<IEvsCamera> acquireCamera(const std::string&) override { return cam_; }
    void releaseCamera() override { /* 常驻：采集进程自己持有相机 */ }

    Restart restartCameraStream() override {
        // cam_ 为空说明 init 没成功/相机没开：V4l2 后端本身是支持软恢复的，
        // 所以这是"失败"而不是"不支持"（调用方会退到重开相机，不会误以为没能力）。
        if (cam_ == nullptr) return Restart::kFailed;
        return cam_->restartCapture() ? Restart::kOk : Restart::kFailed;
    }

    android::sp<IEvsDisplay> openDisplay() override { return nullptr; }
    void closeDisplay() override {}
    DisplayState displayState() override { return DisplayState::NOT_OPEN; }

  private:
    android::sp<V4l2Camera> cam_;
};

std::unique_ptr<Backend> makeV4l2Backend() { return std::make_unique<V4l2Backend>(); }

}  // namespace evsproxy
