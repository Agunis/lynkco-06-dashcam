// preload_rename.cpp — 让"厂商 EVS HAL"注册到另一个 HIDL 实例名下
//
// 背景：HIDL 服务名（instance name）编译进厂商 HAL 里，通常是 "default"。
// 我们的代理要占用 "default"，就得让厂商 HAL 换一个名字（如 "evs_vendor"）。
//
// 做法：不改二进制、不动 /vendor，用 LD_PRELOAD 覆盖
//   android::hardware::details::registerAsServiceInternal()
// 在厂商 HAL 注册服务时把名字替换掉，其余逻辑原样转发。
//
// 用法（车上）：
//   setprop ctl.stop vendor.evs-hal-mock
//   LD_PRELOAD=/data/local/tmp/libevsrename.so EVS_RENAME_TO=evs_vendor \
//     /vendor/bin/hw/android.hardware.automotive.evs@1.0-service &
//   /data/local/tmp/evs_proxy --backend=hidl --vendor-instance=evs_vendor &
//
// 环境变量：
//   EVS_RENAME_TO   目标实例名（默认 evs_vendor）
//   EVS_RENAME_FROM 只改这个原名（默认改 "default"）
//   EVS_RENAME_LOG  设 1 时把原始注册名打到 logcat（第一次上车用来确认名字）
#include <dlfcn.h>
#include <log/log.h>

#include <android/hidl/base/1.0/IBase.h>
#include <hidl/ServiceManagement.h>

#include <cstdlib>

#ifndef EVS_REAL_SYMBOL
#define EVS_REAL_SYMBOL "_ZN7android8hardware7details25registerAsServiceInternalERKNS_2spINS_4hidl4base4V1_05IBaseEEERKNSt3__112basic_stringIcNSA_11char_traitsIcEENSA_9allocatorIcEEEE"
#endif
#include <string>

namespace android {
namespace hardware {
namespace details {

using ::android::hidl::base::V1_0::IBase;

status_t registerAsServiceInternal(const sp<IBase>& service, const std::string& name) {
    // 真实的 registerAsServiceInternal 在 libhidlbase 里；符号名由构建脚本注入
    // （NDK 与平台 libc++ 的 ABI 命名空间不同，mangled 名必须按 __1 生成）
    static auto real = reinterpret_cast<status_t (*)(const sp<IBase>&, const std::string&)>(
        dlsym(RTLD_NEXT, EVS_REAL_SYMBOL));

    std::string target = name;
    const char* from = getenv("EVS_RENAME_FROM");
    const char* to = getenv("EVS_RENAME_TO");
    const bool logIt = getenv("EVS_RENAME_LOG") != nullptr && std::string(getenv("EVS_RENAME_LOG")) == "1";

    if (logIt) {
        ALOGI("evsrename: vendor HAL registers as '%s'", name.c_str());
    }
    if (from == nullptr) from = "default";
    if (to == nullptr) to = "evs_vendor";
    if (name == from) {
        target = to;
        ALOGI("evsrename: renamed '%s' -> '%s'", name.c_str(), target.c_str());
    }
    if (real == nullptr) {
        ALOGE("evsrename: real registerAsServiceInternal not found");
        return android::UNKNOWN_ERROR;
    }
    return real(service, target);
}

}  // namespace details
}  // namespace hardware
}  // namespace android
