// Backend.h — 代理 HAL 的后端抽象
//
// 两种实现：
//   HidlBackend  : 连"改名后的厂商 HAL"（推荐，显示/采集都复用厂商实现）
//   V4l2Backend  : 自己直采 /dev/video6cif（备用；显示需要另想办法）
#pragma once

#include <memory>
#include <string>
#include <vector>

#include <android/hardware/automotive/evs/1.0/IEvsCamera.h>
#include <android/hardware/automotive/evs/1.0/IEvsDisplay.h>
#include <android/hardware/automotive/evs/1.0/IEvsEnumerator.h>

namespace evsproxy {

using android::hardware::automotive::evs::V1_0::CameraDesc;
using android::hardware::automotive::evs::V1_0::DisplayState;
using android::hardware::automotive::evs::V1_0::IEvsCamera;
using android::hardware::automotive::evs::V1_0::IEvsDisplay;

class Backend {
  public:
    virtual ~Backend() = default;

    virtual bool init() = 0;
    virtual const char* name() const = 0;

    // 相机
    virtual std::vector<CameraDesc> cameraList() = 0;
    // 注意：整个进程只应打开一台后端相机（厂商 HAL 是单消费者）。
    // ProxyEnumerator 会记账并在出现第二个相机 id 时打 ALOGW（admitBackendCamera）——
    // 只告警不拦截，因为车上 getCameraList 有 avm/apa/rvc 三个视图 id，360 可能换 id。
    virtual android::sp<IEvsCamera> acquireCamera(const std::string& cameraId) = 0;
    virtual void releaseCamera() = 0;

    // 软恢复的结果。旧接口返回 bool，把"后端没有这个能力"和"试了但失败"压成同一个
    // false，调用方只能记一句含糊的日志。分开之后调用方可以对 kFailed 再退一步
    // （重开相机），对 kUnsupported 直接放弃软恢复。
    enum class Restart {
        kOk,           // 流已重开
        kUnsupported,  // 这个后端没有软恢复能力（默认实现）
        kFailed,       // 试过了，但流没恢复
    };

    // 软恢复：只重开采集流（STREAMOFF/ON + 重新入队），不动相机句柄，
    // 客户端只会断流约 1 秒。引擎掉帧（比如从 25fps 掉到 8fps）时用。
    virtual Restart restartCameraStream() { return Restart::kUnsupported; }

    // 显示（透传）
    virtual android::sp<IEvsDisplay> openDisplay() = 0;
    virtual void closeDisplay() = 0;
    virtual DisplayState displayState() = 0;
};

std::unique_ptr<Backend> makeHidlBackend(const std::string& instanceName);
std::unique_ptr<Backend> makeV4l2Backend();

// 进程内后端：直接包住厂商 enumerator 对象（LD_PRELOAD 包裹方案用）
std::unique_ptr<Backend> makeDirectBackend(
    android::sp<android::hardware::automotive::evs::V1_0::IEvsEnumerator> enumerator);

}  // namespace evsproxy
