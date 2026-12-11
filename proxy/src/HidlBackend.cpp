// HidlBackend.cpp — 连"改名后的厂商 HAL"（实例名默认 evs_vendor）
#include <log/log.h>

#include "Backend.h"

namespace evsproxy {

class HidlBackend : public Backend {
  public:
    explicit HidlBackend(std::string instance) : instance_(std::move(instance)) {}

    bool init() override {
        enumerator_ = android::hardware::automotive::evs::V1_0::IEvsEnumerator::getService(
            instance_);
        if (enumerator_ == nullptr) {
            ALOGE("HidlBackend: getService('%s') failed", instance_.c_str());
            return false;
        }
        ALOGI("HidlBackend: connected to vendor HAL instance '%s'", instance_.c_str());
        return true;
    }

    const char* name() const override { return "hidl"; }

    std::vector<CameraDesc> cameraList() override {
        std::vector<CameraDesc> out;
        if (enumerator_ == nullptr) return out;
        auto r = enumerator_->getCameraList(
            [&](const android::hardware::hidl_vec<CameraDesc>& cams) {
                out.assign(cams.begin(), cams.end());
                for (const auto& c : cams) {
                    ALOGI("HidlBackend: camera '%s'", c.cameraId.c_str());
                }
            });
        if (!r.isOk()) ALOGE("HidlBackend: getCameraList failed");
        return out;
    }

    android::sp<IEvsCamera> acquireCamera(const std::string& cameraId) override {
        if (camera_ != nullptr) return camera_;  // 只允许一个后端相机
        if (enumerator_ == nullptr) return nullptr;
        camera_ = enumerator_->openCamera(android::hardware::hidl_string(cameraId));
        ALOGI("HidlBackend: openCamera('%s') -> %p", cameraId.c_str(), camera_.get());
        return camera_;
    }

    void releaseCamera() override {
        if (camera_ != nullptr) {
            auto r = enumerator_->closeCamera(camera_);
            if (!r.isOk()) ALOGW("HidlBackend: closeCamera failed");
            camera_.clear();
        }
    }

    android::sp<IEvsDisplay> openDisplay() override {
        if (display_ == nullptr && enumerator_ != nullptr) {
            display_ = enumerator_->openDisplay();
        }
        return display_;
    }

    void closeDisplay() override {
        if (display_ != nullptr && enumerator_ != nullptr) {
            auto r = enumerator_->closeDisplay(display_);
            if (!r.isOk()) ALOGW("HidlBackend: closeDisplay failed");
            display_.clear();
        }
    }

    DisplayState displayState() override {
        if (enumerator_ == nullptr) return DisplayState::NOT_OPEN;
        return enumerator_->getDisplayState().withDefault(DisplayState::NOT_OPEN);
    }

  private:
    std::string instance_;
    android::sp<android::hardware::automotive::evs::V1_0::IEvsEnumerator> enumerator_;
    android::sp<IEvsCamera> camera_;
    android::sp<IEvsDisplay> display_;
};

std::unique_ptr<Backend> makeHidlBackend(const std::string& instanceName) {
    return std::make_unique<HidlBackend>(instanceName);
}

}  // namespace evsproxy
