#include "ProxyEnumerator.h"
#include <cstdio>
#include <cstring>
#include <sys/types.h>
#include <hwbinder/IPCThreadState.h>

#include <log/log.h>

#include "ProxyDisplay.h"
#include "Uptime.h"

namespace evsproxy {

namespace {

// 进程级"当前打开的后端相机"记账：只用来告警，**不拦截**。
// 为什么不拦：getCameraList 有 3 个 id（avm/apa/rvc，同一物理源的不同视图），厂商 360 可能
// 在不同场景换 id（倒车用 rvc），记录仪自己也用 avm。硬拦会让第二个 id 拿不到相机 ——
// 360 黑屏比"两边互踢"更糟。所以这里只把不变量变成可观测的告警，行为保持原样。
std::mutex gCameraTokenMutex;
std::string gCameraTokenOwner;   // 空 = 还没人打开

}  // namespace

bool admitBackendCamera(const std::string& cameraId) {
    std::lock_guard<std::mutex> lock(gCameraTokenMutex);
    if (gCameraTokenOwner.empty() || gCameraTokenOwner == cameraId) {
        gCameraTokenOwner = cameraId;
        return true;
    }
    // 同一 id 的重开/软恢复是正常的；不同 id 才是"可能有第二个消费者"，值得留痕。
    ALOGW("ProxyEnumerator: backend camera '%s' already open, opening '%s' too "
          "(厂商 HAL 是单消费者，可能互踢 —— 见 docs/B3-proxy-hal.md 的实验第 4 条)",
          gCameraTokenOwner.c_str(), cameraId.c_str());
    return true;
}

void releaseBackendCameraClaim(const std::string& cameraId) {
    std::lock_guard<std::mutex> lock(gCameraTokenMutex);
    if (gCameraTokenOwner == cameraId) gCameraTokenOwner.clear();
}

ProxyEnumerator::ProxyEnumerator(std::unique_ptr<Backend> backend) : backend_(std::move(backend)) {}

android::hardware::Return<void> ProxyEnumerator::getCameraList(getCameraList_cb _hidl_cb) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<CameraDesc> list = backend_->cameraList();
    // 原样返回厂商列表（avm/apa/rvc），不要自己编，否则 evsapp 会走错分支
    descs_ = list;
    _hidl_cb(list);
    return android::hardware::Void();
}

android::hardware::Return<android::sp<IEvsCamera>> ProxyEnumerator::openCamera(
    const android::hardware::hidl_string& cameraId) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::string id = cameraId.c_str();
    // 我们自己的录制进程用 "<id>@dashcam" 打开，代理据此区分厂商客户端，
    // 不依赖 /proc/<pid>/comm（SELinux 可能不允许读）
    bool isDashcamTag = false;
    {
        const std::string suffix = "@dashcam";
        if (id.size() > suffix.size() &&
            id.compare(id.size() - suffix.size(), suffix.size(), suffix) == 0) {
            isDashcamTag = true;
            id.erase(id.size() - suffix.size());
        }
    }

    auto it = sessions_.find(id);
    if (it == sessions_.end()) {
        // 注意：CameraSession 继承自 HIDL 接口（RefBase），必须用 sp 持有；
        // 之前用 shared_ptr 会和 startVideoStream(this) 里的 sp 形成双重所有权 -> double free
        android::sp<CameraSession> session = new CameraSession(backend_.get(), id);
        it = sessions_.emplace(id, session).first;
    }
    CameraDesc desc{};
    for (const auto& d : descs_) {
        if (d.cameraId == id) { desc = d; break; }
    }
    if (desc.cameraId.empty()) desc.cameraId = id;
    // 方案 F：惰性开相机。
    // 旧代码在 openCamera 里就 acquireCamera()（厂商会初始化硬件/开 GMSL 链路），
    // 启动瞬间我们的 dashcamd 可能比厂商 360 更早调 openCamera，抢在它前面把
    // 硬件初始化了。改成等第一次 startVideoStream（或 getExtendedInfo）再开。
    // CameraSession::start() 里已经处理 backendCamera_ == nullptr 的情况。
    // 判断调用者是不是我们自己的录制进程（用于区分"厂商客户端"）
    bool isDashcam = false;
    int callerPid = -1;
    {
        int pid = android::hardware::IPCThreadState::self()->getCallingPid();
        callerPid = pid;
        char path[64], comm[64] = {0};
        snprintf(path, sizeof(path), "/proc/%d/comm", pid);
        FILE* cf = fopen(path, "r");
        if (cf != nullptr) {
            if (fgets(comm, sizeof(comm), cf) == nullptr) comm[0] = 0;
            fclose(cf);
            for (char* c = comm; *c; c++) if (*c == '\n') *c = 0;
        }
        isDashcam = (strcmp(comm, "dashcamd") == 0) || isDashcamTag;
    }
    android::sp<ProxyCamera> cam = new ProxyCamera(it->second, id, desc, isDashcam, callerPid);
    ALOGI("[t=%llds] ProxyEnumerator: openCamera(%s) -> proxy (dashcam=%d pid=%d)",
          (long long)bootSec(), id.c_str(), isDashcam ? 1 : 0, callerPid);
    return cam;
}

android::hardware::Return<void> ProxyEnumerator::closeCamera(
    const android::sp<IEvsCamera>& carCamera) {
    if (carCamera == nullptr) return android::hardware::Void();
    android::sp<ProxyCamera> proxy = static_cast<ProxyCamera*>(carCamera.get());
    if (proxy != nullptr) {
        auto r = proxy->stopVideoStream();
        if (!r.isOk()) ALOGW("ProxyEnumerator: stopVideoStream failed");
    }
    return android::hardware::Void();
}

android::hardware::Return<android::sp<IEvsDisplay>> ProxyEnumerator::openDisplay() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (display_ == nullptr) display_ = new ProxyDisplay(backend_.get());
    return android::sp<IEvsDisplay>(display_);
}

android::hardware::Return<void> ProxyEnumerator::closeDisplay(
    const android::sp<IEvsDisplay>& display) {
    (void)display;
    std::lock_guard<std::mutex> lock(mutex_);
    backend_->closeDisplay();
    display_.clear();
    return android::hardware::Void();
}

android::hardware::Return<DisplayState> ProxyEnumerator::getDisplayState() {
    return backend_->displayState();
}

}  // namespace evsproxy
