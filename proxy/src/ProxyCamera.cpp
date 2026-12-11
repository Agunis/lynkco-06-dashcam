#include "ProxyCamera.h"
#include "EvsStateReport.h"
#include "ProxyEnumerator.h"   // 进程内单消费者令牌
#include "Uptime.h"

#include <log/log.h>

namespace evsproxy {

static int64_t nowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// 软恢复结果 -> 日志。kUnsupported 是"后端没有这个能力"，kFailed 是"试了但没成功"；
// 两者的后续处置不同（后者值得退到重开相机），所以文案必须分开。
static void logRestartResult(const char* where, Backend::Restart r) {
    switch (r) {
        case Backend::Restart::kOk:
            ALOGI("CameraSession: %s soft restart ok", where);
            break;
        case Backend::Restart::kUnsupported:
            ALOGW("CameraSession: %s: backend does not support soft restart", where);
            break;
        case Backend::Restart::kFailed:
            ALOGW("CameraSession: %s: soft restart failed", where);
            break;
    }
}

android::sp<IEvsCamera> CameraSession::acquireBackendCameraLocked() {
    admitBackendCamera(cameraId_);   // 只告警不拦截：第二个相机 id 会留痕
    android::sp<IEvsCamera> cam = backend_->acquireCamera(cameraId_);
    if (cam == nullptr) {
        // 没开起来就别占着令牌，否则别的 cameraId 永远打不开（重试同一 id 不受影响）
        releaseBackendCameraClaim(cameraId_);
    }
    return cam;
}

CameraSession::CameraSession(Backend* backend, std::string cameraId)
    : backend_(backend),
      cameraId_(std::move(cameraId)),
      hub_([this](const BufferDesc& b) {
          // 所有客户端都用完 -> 归还给后端（不持锁调用，避免与 stop 死锁）
          android::sp<IEvsCamera> cam;
          {
              std::lock_guard<std::mutex> lock(camMutex_);
              cam = backendCamera_;
          }
          if (cam != nullptr) {
              auto r = cam->doneWithFrame(b);
              if (!r.isOk()) ALOGW("CameraSession: backend doneWithFrame failed");
          }
      }) {
    watchdog_ = std::thread([this] { watchdogLoop(); });
    // 身份日志：冷启动时如果出现两个 CameraSession，这里会打两行（排查"360 连着却没帧"）
    ALOGI("CameraSession %p created for cameraId=%s", (void*)this, cameraId_.c_str());
}

CameraSession::~CameraSession() {
    alive_.store(false);
    if (watchdog_.joinable()) watchdog_.join();
    stop();
}

bool CameraSession::ensureCamera() {
    std::lock_guard<std::mutex> lock(camMutex_);
    if (backendCamera_ != nullptr) return true;
    backendCamera_ = acquireBackendCameraLocked();
    if (backendCamera_ == nullptr) {
        ALOGE("CameraSession: acquireCamera(%s) failed", cameraId_.c_str());
        return false;
    }
    ALOGI("[t=%llds] CameraSession: backend camera opened (%s)", (long long)bootSec(), cameraId_.c_str());
    return true;
}

bool CameraSession::start() {
    android::sp<IEvsCamera> cam;
    {
        std::lock_guard<std::mutex> lock(camMutex_);
        cam = backendCamera_;
        // 注意：不要因为"几秒没帧"就去重启后端流。
        // 厂商渲染器暂停（熄屏/切视图）时本来就会停几秒，重启后端会让厂商 HAL
        // 的 startVideoStream 失败（它只允许一路），之后所有客户端都黑屏。
        if (started_ && cam != nullptr) return true;
        if (cam == nullptr) {
            cam = acquireBackendCameraLocked();
            backendCamera_ = cam;
        }
        if (cam == nullptr) return false;
    }

    auto r = cam->startVideoStream(this);
    if (!r.isOk() || r.withDefault(EvsResult::UNDERLYING_SERVICE_ERROR) != EvsResult::OK) {
        ALOGE("CameraSession: backend startVideoStream failed, re-acquiring camera");
        // 后端多半处于坏状态：释放重新打开一次（这是唯一可靠的恢复方式）
        {
            std::lock_guard<std::mutex> lock(camMutex_);
            backend_->releaseCamera();
            backendCamera_ = nullptr;
            started_ = false;
            cam = acquireBackendCameraLocked();
            backendCamera_ = cam;
        }
        if (cam != nullptr) {
            hub_.resetVendorState();   // 新相机的新 buffer 集合
            auto r2 = cam->startVideoStream(this);
            if (r2.isOk() && r2.withDefault(EvsResult::UNDERLYING_SERVICE_ERROR) == EvsResult::OK) {
                std::lock_guard<std::mutex> lock(camMutex_);
                started_ = true;
                startedNs_.store(nowNs());
                ALOGI("CameraSession: backend stream recovered after re-acquire");
                return true;
            }
        }
        ALOGE("CameraSession: backend startVideoStream failed (after re-acquire)");
        std::lock_guard<std::mutex> lock(camMutex_);
        started_ = false;
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(camMutex_);
        started_ = true;
        startedNs_.store(nowNs());
        lastFrameNs_.store(0);
    }
    hub_.notifyStreamRestart();   // 启动期让路窗口从这里开始算
    ALOGI("[t=%llds] CameraSession: stream started (%s)", (long long)bootSec(), cameraId_.c_str());
    return true;
}

void CameraSession::stop() {
    android::sp<IEvsCamera> cam;
    {
        std::lock_guard<std::mutex> lock(camMutex_);
        cam = backendCamera_;
        started_ = false;
    }
    if (cam != nullptr) {
        auto r = cam->stopVideoStream();
        if (!r.isOk()) ALOGW("CameraSession: stopVideoStream failed");
    }
    backend_->releaseCamera();
    std::lock_guard<std::mutex> lock(camMutex_);
    backendCamera_.clear();
}

void CameraSession::watchdogLoop() {
    // 掉帧自愈：引擎用久了采集端会劣化（实测 25fps → 8fps，360/补盲一起卡），
    // 但相机句柄没坏 —— 只要重开采集流就能恢复。这里按 5 秒窗口测实际帧率，
    // 连续 30 秒 <8fps 就来一次软恢复（断流约 1 秒，不换段、不重连）。
    int64_t rateAtNs = nowNs();
    uint64_t rateFrames = hub_.stats().frames;
    int lowFpsStreak = 0;
    int softRestarts = 0;
    int64_t lastSoftNs = 0;

    while (alive_.load()) {
        for (int i = 0; i < 20 && alive_.load(); i++) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        if (!alive_.load()) break;

        reportVendorEvsClients((int)hub_.vendorCount());

        // ---- 帧率监测 + 软恢复 ----
        {
            int64_t now3 = nowNs();
            int64_t winMs = (now3 - rateAtNs) / 1000000;
            if (winMs >= 5000) {
                uint64_t frames = hub_.stats().frames;
                double fps = (double)(frames - rateFrames) * 1000.0 / (double)winMs;
                rateAtNs = now3;
                rateFrames = frames;
                if (proxyUptimeSec() > 60 && fps > 0.5 && fps < 8.0) {
                    lowFpsStreak++;
                    ALOGW("[t=%llds] CameraSession: low fps %.1f (%d/6)", (long long)proxyUptimeSec(),
                          fps, lowFpsStreak);
                } else {
                    lowFpsStreak = 0;
                    if (fps >= 15.0) softRestarts = 0;
                }
                // 手动触发：touch /data/local/tmp/evs_soft_restart（排障用，root 才能写）
                if (access("/data/local/tmp/evs_soft_restart", F_OK) == 0) {
                    unlink("/data/local/tmp/evs_soft_restart");
                    ALOGW("[t=%llds] CameraSession: soft restart requested by file",
                          (long long)proxyUptimeSec());
                    hub_.resetVendorState();
                    hub_.notifyStreamRestart();
                    logRestartResult("manual", backend_->restartCameraStream());
                }
                if (lowFpsStreak >= 6) {
                    lowFpsStreak = 0;
                    if (now3 - lastSoftNs > 20000000000LL) {
                        lastSoftNs = now3;
                        softRestarts++;
                        ALOGW("[t=%llds] CameraSession: soft-restart capture (attempt %d)",
                              (long long)proxyUptimeSec(), softRestarts);
                        // 关键：先把 hub 的记账清掉（客户端扣住的旧投递作废），
                        // 否则 restartCapture 只能收回"空闲"buffer，池子还是枯的。
                        hub_.resetVendorState();
                        hub_.notifyStreamRestart();
                        logRestartResult("low-fps", backend_->restartCameraStream());
                    }
                }
            }
        }

        bool stale = false;
        bool neverHadFrames = false;
        int64_t since = 0;          // 距上一帧多久（stale 判定要用，放外面）
        {
            std::lock_guard<std::mutex> lock(camMutex_);
            if (!started_) continue;
            int64_t now = nowNs();
            int64_t last = lastFrameNs_.load();
            neverHadFrames = (last == 0);
            since = (last > 0) ? (now - last) : (now - startedNs_.load());
            stale = since > 3000000000LL;
        }
        if (stale) {
            // 分级恢复（方案 D）：
            //  1) 启动 60 秒内绝不重启后端流 —— 厂商 360 正在初始化，一重启它的流就断；
            //  2) 有厂商客户端在流里时，先多等 7 秒确认是真断流（10 秒）。
            static int64_t lastRecover = 0;
            int64_t now2 = nowNs();
            size_t vendorN = hub_.vendorCount();
            // 启动窗口内一般不动后端流（360 正在初始化）。但有一个例外：
            // **一帧都没收到过**说明相机在 open 时还没就绪（冷启动常见），
            // 这时候必须重开，否则会一直黑到 60 秒窗口结束（2026-11-18 实车踩到）。
            if (neverHadFrames && since > 5000000000LL) {
                ALOGW("[t=%llds] CameraSession: not a single frame in %llds, restarting backend early",
                      (long long)proxyUptimeSec(), (long long)(since / 1000000000LL));
            } else if (proxyUptimeSec() < 60) {
                static int64_t lastBootWarn = 0;
                if (now2 - lastBootWarn > 5000000000LL) {
                    lastBootWarn = now2;
                    ALOGW("[t=%llds] CameraSession: no frames during boot window, NOT restarting (vendor=%zu)",
                          (long long)proxyUptimeSec(), vendorN);
                }
                continue;
            }
            if (vendorN > 0 && since < 10000000000LL) {
                ALOGW("[t=%llds] CameraSession: no frames %llds but vendor=%zu active, waiting",
                      (long long)proxyUptimeSec(), (long long)(since / 1000000000LL), vendorN);
                continue;
            }
            // 卡死（含开机后一帧都没有、厂商客户端又占着）：先做**软恢复**
            // （只重开采集流，不动相机句柄）—— 比 release/acquire 温和得多，
            // 不会让厂商 HAL 的 startVideoStream 失败。连续两次无效才升级到重开相机。
            {
                static int softTries = 0;
                static int64_t lastSoftTry = 0;
                if (softTries < 2 && now2 - lastSoftTry > 5000000000LL) {
                    lastSoftTry = now2;
                    softTries++;
                    ALOGW("[t=%llds] CameraSession: stalled %llds, soft-restart capture (%d/2)",
                          (long long)proxyUptimeSec(), (long long)(since / 1000000000LL), softTries);
                    hub_.resetVendorState();
                    hub_.notifyStreamRestart();
                    Backend::Restart r = backend_->restartCameraStream();
                    if (r == Backend::Restart::kOk) {
                        lastFrameNs_.store(0);
                        startedNs_.store(nowNs());
                        continue;
                    }
                    if (r == Backend::Restart::kUnsupported) {
                        ALOGW("CameraSession: backend does not support soft restart, "
                              "falling back to re-acquire");
                    } else {
                        ALOGW("CameraSession: soft restart failed, falling back to re-acquire");
                    }
                } else if (now2 - lastSoftTry > 30000000000LL) {
                    softTries = 0;   // 30 秒没再卡就重置计数
                }
            }
            if (lastRecover != 0 && now2 - lastRecover < 15000000000LL) continue;  // 15 秒冷却
            lastRecover = now2;
            ALOGW("[t=%llds] CameraSession: no frames for %llds, re-acquiring backend camera (vendor=%zu)",
                  (long long)proxyUptimeSec(), (long long)(since / 1000000000LL), vendorN);
            {
                std::lock_guard<std::mutex> lock(camMutex_);
                started_ = false;
            }
            backend_->releaseCamera();
            {
                std::lock_guard<std::mutex> lock(camMutex_);
                backendCamera_ = acquireBackendCameraLocked();
                startedNs_.store(nowNs());
                lastFrameNs_.store(0);
            }
            hub_.resetVendorState();   // 新相机的新 buffer 集合
            start();  // start() 内部会先 stop 再开
        }
    }
}

android::hardware::Return<void> CameraSession::deliverFrame(const BufferDesc& buffer) {
    lastFrameNs_.store(nowNs());
    hub_.broadcast(buffer);
    return android::hardware::Void();
}

// ============================ ProxyCamera ============================

ProxyCamera::ProxyCamera(android::sp<CameraSession> session, std::string clientTag,
                         CameraDesc desc, bool isDashcam, int callerPid)
    : session_(std::move(session)), clientTag_(std::move(clientTag)), desc_(std::move(desc)),
      isDashcam_(isDashcam), callerPid_(callerPid) {}

android::hardware::Return<void> ProxyCamera::getCameraInfo(getCameraInfo_cb _hidl_cb) {
    // 优先返回后端相机自己的描述（厂商可能在里面放了视图/传感器信息）
    android::sp<IEvsCamera> backend = session_->backendCamera();
    if (backend != nullptr) {
        auto r = backend->getCameraInfo([&](const CameraDesc& d) { _hidl_cb(d); });
        if (r.isOk()) return android::hardware::Void();
    }
    ALOGI("ProxyCamera[%s]: getCameraInfo (cached desc)", clientTag_.c_str());
    CameraDesc desc = desc_;
    if (desc.cameraId.empty()) desc.cameraId = clientTag_;
    _hidl_cb(desc);
    return android::hardware::Void();
}

android::hardware::Return<EvsResult> ProxyCamera::setMaxFramesInFlight(uint32_t bufferCount) {
    // 转发给后端（部分实现用它决定缓冲深度/出帧节奏）
    android::sp<IEvsCamera> backend = session_->backendCamera();
    if (backend == nullptr) return EvsResult::OK;
    return backend->setMaxFramesInFlight(bufferCount);
}

android::hardware::Return<EvsResult> ProxyCamera::startVideoStream(
    const android::sp<IEvsCameraStream>& receiver) {
    if (receiver == nullptr) return EvsResult::INVALID_ARG;
    if (streaming_) {
        ALOGW("ProxyCamera[%s]: already streaming", clientTag_.c_str());
        return EvsResult::OK;
    }
    client_ = receiver;
    session_->hub()->addClient(receiver, isDashcam_, callerPid_);
    if (!session_->start()) {
        session_->hub()->removeClient(receiver);
        client_.clear();
        return EvsResult::UNDERLYING_SERVICE_ERROR;
    }
    streaming_ = true;
    if (!isDashcam_) vendorEvsClientAdd();
    ALOGI("[t=%llds] ProxyCamera[%s]: startVideoStream, clients=%zu vendor=%d",
          (long long)bootSec(), clientTag_.c_str(), session_->hub()->clientCount(), vendorEvsClientCount());
    return EvsResult::OK;
}

android::hardware::Return<void> ProxyCamera::doneWithFrame(const BufferDesc& buffer) {
    session_->hub()->release(buffer);
    return android::hardware::Void();
}

android::hardware::Return<void> ProxyCamera::stopVideoStream() {
    if (!streaming_) return android::hardware::Void();
    if (client_ != nullptr) {
        session_->hub()->removeClient(client_);
        session_->hub()->dropClientBuffers(client_);
        client_.clear();
    }
    streaming_ = false;
    if (!isDashcam_) vendorEvsClientRemove();
    // 重要：后端流不随客户端停止。
    // 实测停掉之后厂商 HAL 的 startVideoStream 再起会失败，导致 360 和我们自己
    // 都拿不到帧（黑屏）。后端流一旦开始就让它一直跑。
    ALOGI("[t=%llds] ProxyCamera[%s]: stopVideoStream, clients=%zu vendor=%d",
          (long long)bootSec(), clientTag_.c_str(), session_->hub()->clientCount(), vendorEvsClientCount());
    return android::hardware::Void();
}

android::hardware::Return<int32_t> ProxyCamera::getExtendedInfo(uint32_t opaqueIdentifier) {
    // 厂商扩展：evsrenderengine 用它读 cameraInfo（摄像头在线状态）。
    // 之前这里返回 -1，导致引擎判定相机异常（0xffffffff）每 4 秒重建接口。
    // 惰性开相机（方案 F）：后端还没开就现在开，保证这里拿得到真实状态。
    android::sp<IEvsCamera> backend = session_->backendCamera();
    if (backend == nullptr) {
        session_->ensureCamera();
        backend = session_->backendCamera();
    }
    if (backend == nullptr) return -1;
    // 记录 360 实际用了哪些扩展 ID（standalone 重写 HAL 时要一一对齐）
    auto r = backend->getExtendedInfo(opaqueIdentifier);
    ALOGI("ProxyCamera: getExtendedInfo(0x%x) -> %d", opaqueIdentifier,
          r.isOk() ? r.withDefault(-999) : -999);
    return r;
}

android::hardware::Return<EvsResult> ProxyCamera::setExtendedInfo(uint32_t opaqueIdentifier,
                                                                  int32_t opaqueValue) {
    android::sp<IEvsCamera> backend = session_->backendCamera();
    if (backend == nullptr) return EvsResult::UNDERLYING_SERVICE_ERROR;
    ALOGI("ProxyCamera: setExtendedInfo(0x%x, %d)", opaqueIdentifier, opaqueValue);
    return backend->setExtendedInfo(opaqueIdentifier, opaqueValue);
}

}  // namespace evsproxy
