// preload_wrap.cpp — 在厂商 EVS HAL 进程里把它包装成"多播代理"
//
// 原理：
//   厂商 HAL 的 main() 最后会调用
//     android::hardware::details::registerAsServiceInternal(自己的enumerator, "default")
//   我们 LD_PRELOAD 这个库，拦下这次注册：
//     - 用它的 enumerator 构造我们的 ProxyEnumerator（进程内直连，无 binder 开销）
//     - 用我们的代理对象代替它去注册（仍然是 "default"）
//   于是 360 和记录仪连到的都是代理；代理把同一份帧分发给两个客户端。
//
// 优点：不需要第二个 HIDL 实例（绕开 VINTF manifest 限制）、不需要重启车机、
//       显示链路仍然走厂商实现（代理只做转发）。
//
// 回滚：不加载这个库、正常重启 HAL 服务即可（不修改任何文件）。
#include <dlfcn.h>
#include <log/log.h>

#include <android/hardware/automotive/evs/1.0/IEvsEnumerator.h>
#include <android/hidl/base/1.0/IBase.h>
#include <hidl/ServiceManagement.h>

#include <atomic>
#include <spawn.h>
#include <thread>
#include <sys/wait.h>
#include <unistd.h>
#include <fcntl.h>

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <sched.h>
#include <memory>
#include <string>

#include "Backend.h"
#include "ProxyEnumerator.h"

#ifndef EVS_REAL_SYMBOL
#define EVS_REAL_SYMBOL \
    "_ZN7android8hardware7details25registerAsServiceInternalERKNS_2spINS_4hidl4base4V1_05IBaseEEERKNSt3__112basic_stringIcNSA_11char_traitsIcEENSA_9allocatorIcEEEE"
#endif

namespace android {
namespace hardware {
namespace details {

// 由 HAL 进程拉起记录仪守护进程（不依赖 init 服务注册）。
// dashcamd 内部有 flock 单实例保护，重复拉起会立即退出。
static pid_t spawnRecorder() {
    pid_t pid = fork();
    if (pid == 0) {
        setsid();

        // 关键：HAL 进程的 mount namespace 里没有 /sdcard。
        // 切到 init(pid 1) 的 mount namespace，daemon 才能写共享存储。
        int nsfd = ::open("/proc/1/ns/mnt", O_RDONLY);
        if (nsfd >= 0) {
            if (setns(nsfd, CLONE_NEWNS) != 0) {
                // 失败也继续，daemon 会自己重试写盘
            }
            ::close(nsfd);
        }
        int devnull = ::open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, 0);
            dup2(devnull, 1);
            dup2(devnull, 2);
        }
        execl("/vendor/bin/dashcamd", "dashcamd", "--seg=60", "--bitrate=3000000",
              "--max-mb=8000", "--dir=/data/media/0/DashCam", (char*)nullptr);
        _exit(127);
    }
    return pid;
}

// 守护：dashcamd 被杀（例如格式化 U 盘时被 vold kill）后自动重启
static void superviseRecorder(pid_t pid) {
    for (int round = 0; round < 30; ++round) {
        int status = 0;
        if (waitpid(pid, &status, 0) < 0) {
            ALOGE("evswrap: waitpid failed: %s", strerror(errno));
            return;
        }
        ALOGW("evswrap: recorder (pid %d) exited status=%d, restarting in 3s",
              (int)pid, status);
        sleep(3);
        pid = spawnRecorder();
        if (pid <= 0) {
            ALOGE("evswrap: respawn failed, give up");
            return;
        }
        ALOGI("evswrap: recorder respawned (pid %d, round %d)", (int)pid, round + 1);
    }
}

static void startRecorderOnce() {
    static std::atomic<bool> started{false};
    if (started.exchange(true)) return;
    pid_t pid = spawnRecorder();
    if (pid > 0) {
        ALOGI("evswrap: spawned recorder (pid %d)", (int)pid);
        std::thread(superviseRecorder, pid).detach();
    }
}


using ::android::hardware::automotive::evs::V1_0::IEvsEnumerator;
using ::android::hidl::base::V1_0::IBase;

static std::atomic<bool> g_inWrap{false};
static std::atomic<int> g_wrapped{0};

status_t registerAsServiceInternal(const sp<IBase>& service, const std::string& name) {
    static auto real = reinterpret_cast<status_t (*)(const sp<IBase>&, const std::string&)>(
        dlsym(RTLD_NEXT, EVS_REAL_SYMBOL));
    if (real == nullptr) {
        ALOGE("evswrap: real registerAsServiceInternal not found");
        return android::UNKNOWN_ERROR;
    }

    // 我们自己的代理再进来注册时，直接放行
    if (g_inWrap.load()) return real(service, name);

    sp<IEvsEnumerator> evs = IEvsEnumerator::castFrom(service);
    if (evs == nullptr) {
        // 不是 EVS enumerator，原样注册
        return real(service, name);
    }

    ALOGI("evswrap: wrapping EVS enumerator, registering as '%s'", name.c_str());
    sp<evsproxy::ProxyEnumerator> wrapper =
        new evsproxy::ProxyEnumerator(evsproxy::makeDirectBackend(evs));

    g_inWrap.store(true);
    status_t rc = real(static_cast<sp<IBase>>(wrapper), name);
    g_inWrap.store(false);
    if (rc == android::OK) {
        g_wrapped++;
        ALOGI("evswrap: registered proxy as '%s' (wrapped=%d)", name.c_str(), g_wrapped.load());
        // 方案 B：录制进程改由 App 用 root 拉起（su 域，能写 /sdcard、U 盘、App 私有目录）。
        // 这里默认不再 spawn；只有显式放了这个标记文件才回退到旧行为。
        if (::access("/data/local/tmp/dashcam_hal_spawn", F_OK) == 0) {
            ALOGW("evswrap: hal-spawn flag present, using legacy in-HAL recorder");
            startRecorderOnce();
        } else {
            ALOGI("evswrap: recorder is managed by the app (standalone root process)");
        }
    } else {
        ALOGE("evswrap: registration failed: %d", (int)rc);
    }
    return rc;
}

}  // namespace details
}  // namespace hardware
}  // namespace android
