// ProxyDisplay.h — 显示透传：360 的 getTargetBuffer / 上屏全部交给厂商 HAL
#pragma once

#include <android/hardware/automotive/evs/1.0/IEvsDisplay.h>

#include "Backend.h"

namespace evsproxy {

using namespace android::hardware::automotive::evs::V1_0;

class ProxyDisplay : public IEvsDisplay {
  public:
    explicit ProxyDisplay(Backend* backend) : backend_(backend) {}

    android::hardware::Return<void> getDisplayInfo(getDisplayInfo_cb _hidl_cb) override;
    android::hardware::Return<EvsResult> setDisplayState(DisplayState state) override;
    android::hardware::Return<DisplayState> getDisplayState() override;
    android::hardware::Return<void> getTargetBuffer(getTargetBuffer_cb _hidl_cb) override;
    android::hardware::Return<EvsResult> returnTargetBufferForDisplay(
        const BufferDesc& buffer) override;

  private:
    Backend* backend_;
};

}  // namespace evsproxy
