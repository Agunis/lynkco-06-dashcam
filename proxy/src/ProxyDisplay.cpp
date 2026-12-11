#include "ProxyDisplay.h"

#include <log/log.h>

namespace evsproxy {

android::hardware::Return<void> ProxyDisplay::getDisplayInfo(getDisplayInfo_cb _hidl_cb) {
    auto backendDisplay = backend_->openDisplay();
    if (backendDisplay == nullptr) {
        ALOGE("ProxyDisplay: backend openDisplay failed");
        DisplayDesc empty{};
        _hidl_cb(empty);
        return android::hardware::Void();
    }
    auto r = backendDisplay->getDisplayInfo([&](const DisplayDesc& desc) { _hidl_cb(desc); });
    if (!r.isOk()) ALOGE("ProxyDisplay: getDisplayInfo failed");
    return android::hardware::Void();
}

android::hardware::Return<EvsResult> ProxyDisplay::setDisplayState(DisplayState state) {
    auto backendDisplay = backend_->openDisplay();
    if (backendDisplay == nullptr) return EvsResult::UNDERLYING_SERVICE_ERROR;
    return backendDisplay->setDisplayState(state);
}

android::hardware::Return<DisplayState> ProxyDisplay::getDisplayState() {
    return backend_->displayState();
}

android::hardware::Return<void> ProxyDisplay::getTargetBuffer(getTargetBuffer_cb _hidl_cb) {
    auto backendDisplay = backend_->openDisplay();
    if (backendDisplay == nullptr) {
        BufferDesc empty{};
        _hidl_cb(empty);
        return android::hardware::Void();
    }
    auto r = backendDisplay->getTargetBuffer([&](const BufferDesc& buf) { _hidl_cb(buf); });
    if (!r.isOk()) ALOGE("ProxyDisplay: getTargetBuffer failed");
    return android::hardware::Void();
}

android::hardware::Return<EvsResult> ProxyDisplay::returnTargetBufferForDisplay(
    const BufferDesc& buffer) {
    auto backendDisplay = backend_->openDisplay();
    if (backendDisplay == nullptr) return EvsResult::UNDERLYING_SERVICE_ERROR;
    return backendDisplay->returnTargetBufferForDisplay(buffer);
}

}  // namespace evsproxy
