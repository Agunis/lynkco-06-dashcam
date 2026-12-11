#include "EvsStateReport.h"

#include <atomic>
#include <pthread.h>
#include <unistd.h>
#include <cstdio>
#include <cstring>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace {
std::atomic<int> g_vendorClients{0};
const char* kSocketName = "dashcam_evsstate";
}

int vendorEvsClientCount() { return g_vendorClients.load(); }

void reportVendorEvsClients(int count) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return;
    struct sockaddr_un addr = {};
    addr.sun_family = AF_UNIX;
    // 抽象命名空间：第一个字节为 0
    snprintf(addr.sun_path + 1, sizeof(addr.sun_path) - 1, "%s", kSocketName);
    socklen_t len = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + strlen(kSocketName));
    if (connect(fd, (struct sockaddr*)&addr, len) == 0) {
        char buf[32];
        int n = snprintf(buf, sizeof(buf), "v=%d\n", count);
        ssize_t w = write(fd, buf, (size_t)n);
        (void)w;
    }
    close(fd);
}

void vendorEvsClientAdd() {
    int n = ++g_vendorClients;
    reportVendorEvsClients(n);
}

void vendorEvsClientRemove() {
    int n = --g_vendorClients;
    if (n < 0) {
        g_vendorClients.store(0);
        n = 0;
    }
    reportVendorEvsClients(n);
}
