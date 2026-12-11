// main.cpp — 代理 EVS HAL 入口
//
// 部署形态（B3-b）：
//   1) 厂商 HAL 改名为 evs_vendor（LD_PRELOAD 改注册名，或改二进制字符串）
//   2) 本代理注册为 default，360/记录仪连到的都是它
//   3) 代理把 camera 多播、把 display 透传给 evs_vendor
//
// 用法:
//   evs_proxy [--backend=hidl|v4l2] [--vendor-instance=evs_vendor]
#include <log/log.h>
#include <hidl/HidlTransportSupport.h>

#include <cstring>
#include <memory>
#include <string>

#include "Backend.h"
#include "ProxyEnumerator.h"

using android::hardware::configureRpcThreadpool;
using android::hardware::joinRpcThreadpool;
using android::hardware::Status;

int main(int argc, char** argv) {
    std::string backend = "hidl";
    std::string vendorInstance = "evs_vendor";

    for (int i = 1; i < argc; i++) {
        if (strncmp(argv[i], "--backend=", 10) == 0) {
            backend = argv[i] + 10;
        } else if (strncmp(argv[i], "--vendor-instance=", 18) == 0) {
            vendorInstance = argv[i] + 18;
        }
    }

    ALOGI("evs_proxy: backend=%s vendor-instance=%s", backend.c_str(), vendorInstance.c_str());

    std::unique_ptr<evsproxy::Backend> impl;
    if (backend == "v4l2") {
        impl = evsproxy::makeV4l2Backend();
    } else {
        impl = evsproxy::makeHidlBackend(vendorInstance);
    }
    if (impl == nullptr || !impl->init()) {
        ALOGE("evs_proxy: backend init failed");
        return 1;
    }

    android::sp<evsproxy::ProxyEnumerator> service =
        new evsproxy::ProxyEnumerator(std::move(impl));

    configureRpcThreadpool(8, true /* callerWillJoin */);
    android::status_t status = service->registerAsService("default");
    if (status != android::OK) {
        ALOGE("evs_proxy: registerAsService failed (%d)", (int)status);
        return 1;
    }
    ALOGI("evs_proxy: registered as android.hardware.automotive.evs@1.0::IEvsEnumerator/default");

    joinRpcThreadpool();
    return 0;
}
