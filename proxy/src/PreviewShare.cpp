// PreviewShare.cpp — 引擎侧共享内存预览实现
#include "PreviewShare.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <log/log.h>

namespace evsproxy {

static constexpr uint32_t CAM_W = 1280;
static constexpr uint32_t CAM_H = 3200;
static constexpr int NCH = 4;

// 从 /data/system/packages.list 里找我们 App 的 uid
static int lookupAppUid() {
    FILE* f = fopen("/data/system/packages.list", "r");
    if (f == nullptr) return -1;
    char line[512];
    int uid = -1;
    while (fgets(line, sizeof(line), f) != nullptr) {
        if (strncmp(line, "com.dashcam.viewer ", 19) == 0) {
            char pkg[256];
            int u = -1;
            if (sscanf(line, "%255s %d", pkg, &u) == 2) uid = u;
            break;
        }
    }
    fclose(f);
    return uid;
}

PreviewShare::PreviewShare() = default;

PreviewShare::~PreviewShare() { stop(); }

void PreviewShare::start() {
    if (running_.load()) return;

    const size_t frameBytes = (size_t)kW * kH * 4;
    mapSize_ = sizeof(PreviewHeader) + frameBytes * 2;
    memfd_ = memfd_create("dashcam_preview", MFD_CLOEXEC);
    if (memfd_ < 0) {
        ALOGE("PreviewShare: memfd_create failed: %s", strerror(errno));
        return;
    }
    if (ftruncate(memfd_, (off_t)mapSize_) != 0) {
        ALOGE("PreviewShare: ftruncate failed: %s", strerror(errno));
        close(memfd_);
        memfd_ = -1;
        return;
    }
    map_ = (uint8_t*)mmap(nullptr, mapSize_, PROT_READ | PROT_WRITE, MAP_SHARED, memfd_, 0);
    if (map_ == MAP_FAILED) {
        ALOGE("PreviewShare: mmap failed");
        map_ = nullptr;
        close(memfd_);
        memfd_ = -1;
        return;
    }
    PreviewHeader* h = (PreviewHeader*)map_;
    h->magic = kMagic;
    h->width = kW;
    h->height = kH;
    h->fps = 8;
    running_.store(true);
    thread_ = std::thread([this] { acceptLoop(); });
    worker_ = std::thread([this] { workerLoop(); });
    ALOGI("PreviewShare: started, %dx%d x2 slots (%zu KB)", kW, kH, mapSize_ / 1024);
}

void PreviewShare::stop() {
    running_.store(false);
    {
        std::lock_guard<std::mutex> lk(pendMu_);
        pendCv_.notify_all();
    }
    if (worker_.joinable()) worker_.join();
    if (srv_ >= 0) {
        ::close(srv_);
        srv_ = -1;
    }
    if (thread_.joinable()) thread_.join();
    int c = client_.exchange(-1);
    if (c >= 0) ::close(c);
    if (map_ != nullptr) {
        munmap(map_, mapSize_);
        map_ = nullptr;
    }
    if (memfd_ >= 0) {
        close(memfd_);
        memfd_ = -1;
    }
}

void PreviewShare::acceptLoop() {
    srv_ = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (srv_ < 0) {
        ALOGE("PreviewShare: socket failed");
        return;
    }
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    const char* name = "dashcam_preview_hd";
    addr.sun_path[0] = '\0';
    memcpy(addr.sun_path + 1, name, strlen(name));
    socklen_t len = offsetof(sockaddr_un, sun_path) + 1 + strlen(name);
    if (bind(srv_, (sockaddr*)&addr, len) < 0) {
        ALOGE("PreviewShare: bind failed: %s", strerror(errno));
        return;
    }
    listen(srv_, 2);
    ALOGI("PreviewShare: listening @%s", name);

    while (running_.load()) {
        int c = accept4(srv_, nullptr, nullptr, SOCK_CLOEXEC);
        if (c < 0) {
            if (errno == EINTR) continue;
            usleep(200000);
            continue;
        }
        // 把 memfd 送过去
        char dummy = 'F';
        iovec iov{&dummy, 1};
        char cmsgbuf[CMSG_SPACE(sizeof(int))];
        msghdr msg{};
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        msg.msg_control = cmsgbuf;
        msg.msg_controllen = sizeof(cmsgbuf);
        cmsghdr* cm = CMSG_FIRSTHDR(&msg);
        cm->cmsg_level = SOL_SOCKET;
        cm->cmsg_type = SCM_RIGHTS;
        cm->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(cm), &memfd_, sizeof(int));
        if (sendmsg(c, &msg, MSG_NOSIGNAL) < 0) {
            ALOGW("PreviewShare: send fd failed: %s", strerror(errno));
            ::close(c);
            continue;
        }
        // 只允许 root 和本 App 的 UID（防止任意本机进程拿相机内存）
        struct ucred cred {};
        socklen_t clen = sizeof(cred);
        if (getsockopt(c, SOL_SOCKET, SO_PEERCRED, &cred, &clen) == 0) {
            if (g_appUid < 0) g_appUid = lookupAppUid();
            bool ok = (cred.uid == 0) || (g_appUid < 0) || (cred.uid == g_appUid);
            ALOGI("PreviewShare: peer uid=%u (app=%d) %s", cred.uid, g_appUid, ok ? "ok" : "denied");
            if (!ok) {
                ::close(c);
                continue;
            }
        }
        int old = client_.exchange(c);
        if (old >= 0) ::close(old);
        ALOGI("PreviewShare: client connected");
        // 起一个看门狗：客户端退出/关闭页面后 socket 会 EOF，
        // 不检测的话引擎会一直按 8fps 合成四宫格（白烧 CPU），实测 App 关了还在烧。
        startClientWatch();
    }
}

void PreviewShare::startClientWatch() {
    if (watchRunning_.exchange(true)) return;   // 已经在看
    watchThread_ = std::thread([this] {
        while (running_.load()) {
            int fd = client_.load();
            if (fd < 0) {
                usleep(200000);
                continue;
            }
            struct pollfd pfd = {fd, POLLIN, 0};
            int r = poll(&pfd, 1, 500);
            if (r > 0 && (pfd.revents & (POLLHUP | POLLERR | POLLNVAL))) {
                int cur = client_.exchange(-1);
                if (cur >= 0) ::close(cur);
                ALOGI("PreviewShare: client closed (peer gone)");
            } else if (r > 0 && (pfd.revents & POLLIN)) {
                char b;
                ssize_t n = ::recv(fd, &b, 1, MSG_PEEK | MSG_DONTWAIT);
                if (n == 0) {                       // EOF
                    int cur = client_.exchange(-1);
                    if (cur >= 0) ::close(cur);
                    ALOGI("PreviewShare: client closed (eof)");
                }
            }
        }
        watchRunning_.store(false);
    });
}

void PreviewShare::submit(const uint8_t* pano, uint32_t strideBytes, int64_t ptsUs) {
    int fd = client_.load();
    if (fd < 0 || map_ == nullptr) return;
    int64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                      std::chrono::steady_clock::now().time_since_epoch())
                      .count();
    if (now - lastSubmitNs_ < 125000000LL) return;   // ~8fps
    lastSubmitNs_ = now;

    // 采集线程只做一次整帧拷贝（帧比合成便宜得多），合成交给 worker 线程，
    // 否则 1280x800 RGBA 的逐像素转换会占满采集线程，把 360 的供帧饿掉（掉帧）。
    {
        std::lock_guard<std::mutex> lk(pendMu_);
        const size_t bytes = (size_t)strideBytes * 3200;   // 全景 1280x3200
        if (panoPending_.size() != bytes) panoPending_.resize(bytes);
        memcpy(panoPending_.data(), pano, bytes);
        ptsPending_ = ptsUs;
        hasPending_ = true;
    }
    pendCv_.notify_one();
}

void PreviewShare::workerLoop() {
    while (running_.load()) {
        std::vector<uint8_t> local;
        int64_t pts = 0;
        {
            std::unique_lock<std::mutex> lk(pendMu_);
            pendCv_.wait(lk, [this] { return hasPending_ || !running_.load(); });
            if (!running_.load()) break;
            local.swap(panoPending_);
            pts = ptsPending_;
            hasPending_ = false;
        }
        if (local.empty()) continue;
        std::lock_guard<std::mutex> lk(mu_);
        if (map_ == nullptr) continue;
        const size_t frameBytes = (size_t)kW * kH * 4;
        uint32_t next = slot_ ? 0 : 1;
        uint8_t* dst = map_ + sizeof(PreviewHeader) + frameBytes * next;
        PreviewHeader* h = (PreviewHeader*)map_;
        h->seq = ++seq_;
        __atomic_thread_fence(__ATOMIC_RELEASE);
        buildMosaic(local.data(), kW * 2, dst);
        h->ptsUs = pts;
        h->slot = next;
        __atomic_thread_fence(__ATOMIC_RELEASE);
        h->seq = ++seq_;
        __atomic_thread_fence(__ATOMIC_RELEASE);
        slot_ = next;
    }
}

// 4 路行交错 YUYV -> 2x2 马赛克 RGBA（每格 640x400，2x2 抽样 + BT.601）
void PreviewShare::buildMosaic(const uint8_t* pano, uint32_t stride, uint8_t* dst) {
    const int cellW = kW / 2, cellH = kH / 2;   // 640x400
    for (int ch = 0; ch < NCH; ch++) {
        const int ox = (ch % 2) * cellW;        // 0/1 -> 左右
        const int oy = (ch / 2) * cellH;        // 0/1 -> 上下
        for (int y = 0; y < cellH; y++) {
            // 源：每 4 行一路；再 2x2 抽样
            const uint8_t* row = pano + (size_t)(ch + (y * 2) * NCH) * stride;
            const uint8_t* row2 = pano + (size_t)(ch + (y * 2 + 1) * NCH) * stride;
            uint8_t* out = dst + ((size_t)(oy + y) * kW + ox) * 4;
            for (int x = 0; x < cellW; x++) {
                // 后路(ch0)和录制保持一致的左右镜像
                const int sx = (ch == 0) ? (cellW - 1 - x) : x;   // 后路
                // YUYV 每像素 2 字节：采样步长 2 像素 = 4 字节；
                // p0[0]/p0[2] 是两个像素的 Y，p0[1]/p0[3] 是 U/V
                const uint8_t* p0 = row + (size_t)sx * 4;
                const uint8_t* p1 = row2 + (size_t)sx * 4;
                int Y = (p0[0] + p1[0] + p0[2] + p1[2]) >> 2;
                int U = (p0[1] + p1[1]) >> 1;
                int V = (p0[3] + p1[3]) >> 1;
                int c = Y - 16, d = U - 128, e = V - 128;
                int r = (298 * c + 409 * e + 128) >> 8;
                int g = (298 * c - 100 * d - 208 * e + 128) >> 8;
                int b = (298 * c + 516 * d + 128) >> 8;
                out[0] = (uint8_t)(r < 0 ? 0 : (r > 255 ? 255 : r));
                out[1] = (uint8_t)(g < 0 ? 0 : (g > 255 ? 255 : g));
                out[2] = (uint8_t)(b < 0 ? 0 : (b > 255 ? 255 : b));
                out[3] = 255;
                out += 4;
            }
        }
    }
}

}  // namespace evsproxy
