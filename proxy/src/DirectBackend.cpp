// DirectBackend.cpp — 进程内后端：直接持有厂商 EVS HAL 的 enumerator 对象
//
// 用于"LD_PRELOAD 包裹厂商 HAL"的方案：
//   厂商 HAL 进程里，我们拦下 registerAsService，把它自己的 enumerator 包进代理，
//   再以原名 `default` 注册。客户端连到的就是代理；代理在进程内直接调用厂商实现，
//   不经过 binder、不需要第二个 HIDL 实例、不需要改 VINTF manifest。
#include <log/log.h>

#include "Backend.h"

namespace evsproxy {

class DirectBackend : public Backend {
  public:
    explicit DirectBackend(android::sp<android::hardware::automotive::evs::V1_0::IEvsEnumerator> e)
        : enumerator_(std::move(e)) {}

    bool init() override { return enumerator_ != nullptr; }
    const char* name() const override { return "direct"; }

    std::vector<CameraDesc> cameraList() override {
        std::vector<CameraDesc> out;
        if (enumerator_ == nullptr) return out;
        auto r = enumerator_->getCameraList(
            [&](const android::hardware::hidl_vec<CameraDesc>& cams) {
                out.assign(cams.begin(), cams.end());
            });
        if (!r.isOk()) ALOGE("DirectBackend: getCameraList failed");
        return out;
    }

    android::sp<IEvsCamera> acquireCamera(const std::string& cameraId) override {
        if (camera_ != nullptr) return camera_;
        if (enumerator_ == nullptr) return nullptr;
        camera_ = enumerator_->openCamera(android::hardware::hidl_string(cameraId));
        ALOGI("DirectBackend: openCamera('%s') -> %p", cameraId.c_str(), camera_.get());
        return camera_;
    }

    void releaseCamera() override {
        if (camera_ != nullptr) {
            auto r = enumerator_->closeCamera(camera_);
            if (!r.isOk()) ALOGW("DirectBackend: closeCamera failed");
            camera_.clear();
        }
    }

    android::sp<IEvsDisplay> openDisplay() override {
        if (display_ == nullptr && enumerator_ != nullptr) display_ = enumerator_->openDisplay();
        return display_;
    }

    void closeDisplay() override {
        if (display_ != nullptr && enumerator_ != nullptr) {
            auto r = enumerator_->closeDisplay(display_);
            if (!r.isOk()) ALOGW("DirectBackend: closeDisplay failed");
            display_.clear();
        }
    }

    DisplayState displayState() override {
        if (enumerator_ == nullptr) return DisplayState::NOT_OPEN;
        return enumerator_->getDisplayState().withDefault(DisplayState::NOT_OPEN);
    }

  private:
    android::sp<android::hardware::automotive::evs::V1_0::IEvsEnumerator> enumerator_;
    android::sp<IEvsCamera> camera_;
    android::sp<IEvsDisplay> display_;
};

std::unique_ptr<Backend> makeDirectBackend(
    android::sp<android::hardware::automotive::evs::V1_0::IEvsEnumerator> enumerator) {
    return std::make_unique<DirectBackend>(std::move(enumerator));
}

}  // namespace evsproxy
