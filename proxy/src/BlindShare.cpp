// BlindShare.cpp — 引擎侧补盲流实现
#include "BlindShare.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <stddef.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <chrono>
#include <log/log.h>

namespace evsproxy {

static constexpr int CAM_W = 1280;
static constexpr int CAM_H = 800;
static constexpr int NCH = 4;
static constexpr int SRC_STRIDE = CAM_W * 2;   // 2560
static constexpr int CAM_LEFT = 2;             // cam2 = 左
static constexpr int CAM_RIGHT = 1;            // cam1 = 右

static inline int64_t nowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// YUYV -> RGB565（最近邻缩放）
static void yuyvToRgb565(const uint8_t* src, int srcW, int srcH, int srcStride,
                         uint16_t* dst, int dstW, int dstH) {
    for (int y = 0; y < dstH; y++) {
        int sy = y * srcH / dstH;
        const uint8_t* row = src + (size_t)sy * srcStride;
        uint16_t* drow = dst + (size_t)y * dstW;
        for (int x = 0; x < dstW; x++) {
            int sx = (x * srcW / dstW) & ~1;
            const uint8_t* p = row + sx * 2;
            int Y = p[0], U = p[1], V = p[3];
            int r = Y + ((359 * (V - 128)) >> 8);
            int g = Y - ((88 * (U - 128) + 183 * (V - 128)) >> 8);
            int b = Y + ((454 * (U - 128)) >> 8);
            if (r < 0) r = 0; else if (r > 255) r = 255;
            if (g < 0) g = 0; else if (g > 255) g = 255;
            if (b < 0) b = 0; else if (b > 255) b = 255;
            drow[x] = (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
        }
    }
}

BlindShare::BlindShare() = default;
BlindShare::~BlindShare() { stop(); }

void BlindShare::start() {
    if (running_.load()) return;
    srv_ = socket(AF_UNIX, SOCK_STREAM, 0);
    if (srv_ < 0) {
        ALOGE("BlindShare: socket failed: %s", strerror(errno));
        return;
    }
    struct sockaddr_un addr {};
    addr.sun_family = AF_UNIX;
    addr.sun_path[0] = 0;                       // abstract
    snprintf(addr.sun_path + 1, sizeof(addr.sun_path) - 1, "%s", kSocket);
    // abstract socket 的 bind 长度必须精确（名字字节数），不能传 sizeof(sockaddr_un)，
    // 否则内核把尾部补零也算进名字，客户端按短名字连会得到 ECONNREFUSED。
    const socklen_t addrLen =
            (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + strlen(kSocket));
    if (bind(srv_, (struct sockaddr*)&addr, addrLen) != 0) {
        ALOGE("BlindShare: bind(%s) failed: %s", kSocket, strerror(errno));
        close(srv_);
        srv_ = -1;
        return;
    }
    listen(srv_, 2);

    ctlSrv_ = socket(AF_UNIX, SOCK_STREAM, 0);
    if (ctlSrv_ >= 0) {
        struct sockaddr_un caddr {};
        caddr.sun_family = AF_UNIX;
        caddr.sun_path[0] = 0;
        snprintf(caddr.sun_path + 1, sizeof(caddr.sun_path) - 1, "%s", kCtlSocket);
        const socklen_t clen =
                (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + strlen(kCtlSocket));
        if (bind(ctlSrv_, (struct sockaddr*)&caddr, clen) == 0) {
            listen(ctlSrv_, 2);
        } else {
            ALOGW("BlindShare: ctl bind failed: %s", strerror(errno));
            close(ctlSrv_);
            ctlSrv_ = -1;
        }
    }

    running_.store(true);
    accept_ = std::thread([this] { acceptLoop(); });
    if (ctlSrv_ >= 0) ctlAccept_ = std::thread([this] { ctlAcceptLoop(); });
    worker_ = std::thread([this] { workerLoop(); });
    ALOGI("BlindShare: listening @%s, %dx%d x2 @%dfps", kSocket, kPaneW, kPaneH, kFps);
}

void BlindShare::stop() {
    running_.store(false);
    { std::lock_guard<std::mutex> lk(pendMu_); pendCv_.notify_all(); }
    dropClient("shutdown");
    if (ctlSrv_ >= 0) { ::close(ctlSrv_); ctlSrv_ = -1; }
    if (ctlAccept_.joinable()) ctlAccept_.join();
    if (srv_ >= 0) { ::close(srv_); srv_ = -1; }
    if (accept_.joinable()) accept_.join();
    if (worker_.joinable()) worker_.join();
    if (watch_.joinable()) watch_.join();
}

void BlindShare::ctlAcceptLoop() {
    while (running_.load()) {
        int fd = accept(ctlSrv_, nullptr, nullptr);
        if (fd < 0) {
            if (!running_.load()) break;
            usleep(200 * 1000);
            continue;
        }
        ALOGI("BlindShare: ctl client connected");
        struct timeval tv {2, 0};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        while (running_.load()) {
            uint8_t b = 0;
            ssize_t n = recv(fd, &b, 1, 0);
            if (n == 0) break;                       // 对端关闭
            if (n < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) continue;   // 读超时：保持连接
                break;
            }
            int side = b & 0x03;
            if (side != side_.load()) {
                ALOGI("BlindShare: side -> %d", side);
                side_.store(side);
            }
            lastCtlNs_.store(nowNs());
        }
        ::close(fd);
        ALOGI("BlindShare: ctl client closed");
        if (nowNs() - lastCtlNs_.load() > 2000000000LL) side_.store(0);
    }
}

void BlindShare::dropClient(const char* why) {
    int fd = client_.exchange(-1);
    if (fd >= 0) {
        ::close(fd);
        ALOGI("BlindShare: client closed (%s)", why);
    }
}

void BlindShare::acceptLoop() {
    while (running_.load()) {
        int fd = accept(srv_, nullptr, nullptr);
        if (fd < 0) {
            if (!running_.load()) break;
            usleep(200 * 1000);
            continue;
        }
        int old = client_.exchange(fd);
        if (old >= 0) ::close(old);
        struct timeval tv {5, 0};
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        int sndbuf = 1 << 20;
        setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
        ALOGI("BlindShare: client connected");
        startClientWatch();
    }
}

void BlindShare::startClientWatch() {
    if (watch_.joinable()) return;
    watch_ = std::thread([this] {
        while (running_.load()) {
            usleep(500 * 1000);
            int fd = client_.load();
            if (fd < 0) continue;
            char b;
            ssize_t r = recv(fd, &b, 1, MSG_PEEK | MSG_DONTWAIT);
            if (r == 0) dropClient("peer gone");
            else if (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK) dropClient("peer error");
        }
    });
}

void BlindShare::submit(const uint8_t* pano, uint32_t strideBytes, int64_t /*ptsUs*/) {
    if (!running_.load() || client_.load() < 0 || pano == nullptr) return;
    int side = side_.load();
    // daemon 2 秒没推状态就当作无转向（防止 daemon 挂掉后一直发）
    if (nowNs() - lastCtlNs_.load() > 2000000000LL) side = 0;
    if (side == 0) return;
    int64_t now = nowNs();
    // 单路：跟摄像头同频（限速间隔要明显小于 40ms，否则会"隔一帧丢一帧"变成 12.5fps）
    // 双路：数据量翻倍，隔一帧发（~12.5fps），避免 socket 带宽和 CPU 翻倍
    const int64_t minGap = (side == 3) ? 70000000LL : 25000000LL;
    if (now - lastSubmitNs_.load() < minGap) return;
    lastSubmitNs_.store(now);

    // 采集线程只拷需要的通道（单路 2MB / 双路 4MB），不做转换
    const size_t paneBytes = (size_t)SRC_STRIDE * CAM_H;
    {
        std::lock_guard<std::mutex> lk(pendMu_);
        if (pend_.size() != paneBytes * 2) pend_.resize(paneBytes * 2);
        if (side == 3) {
            uint8_t* dstL = pend_.data();
            uint8_t* dstR = pend_.data() + paneBytes;
            for (int y = 0; y < CAM_H; y++) {
                const uint8_t* rowL = pano + (size_t)(CAM_LEFT + y * NCH) * SRC_STRIDE;
                const uint8_t* rowR = pano + (size_t)(CAM_RIGHT + y * NCH) * SRC_STRIDE;
                memcpy(dstL + (size_t)y * SRC_STRIDE, rowL, SRC_STRIDE);
                memcpy(dstR + (size_t)y * SRC_STRIDE, rowR, SRC_STRIDE);
            }
        } else {
            const int cam = (side == 1) ? CAM_LEFT : CAM_RIGHT;
            uint8_t* dst = pend_.data();
            for (int y = 0; y < CAM_H; y++) {
                memcpy(dst + (size_t)y * SRC_STRIDE,
                       pano + (size_t)(cam + y * NCH) * SRC_STRIDE, SRC_STRIDE);
            }
        }
        pendSide_ = side;
        hasPending_ = true;
    }
    pendCv_.notify_one();
}

void BlindShare::workerLoop() {
    std::vector<uint8_t> panes;
    int pendSideLocal = 0;
    while (running_.load()) {
        {
            std::unique_lock<std::mutex> lk(pendMu_);
            pendCv_.wait_for(lk, std::chrono::milliseconds(200),
                             [&] { return hasPending_ || !running_.load(); });
            if (!running_.load()) break;
            if (!hasPending_) {
                // 空闲心跳：每 250ms 发一个 size=0 的头，App 据此收起盲区窗口
                int64_t hb = lastHeartbeatNs_.load();
                if (client_.load() >= 0 && nowNs() - hb > 250000000LL) {
                    lastHeartbeatNs_.store(nowNs());
                    BlindHeader h {};
                    h.magic = blindproto::kMagic;
                    h.side = 0;
                    h.size = 0;
                    h.seq = seq_.fetch_add(1);
                    int fd = client_.load();
                    if (fd >= 0) {
                        struct iovec iov[1];
                        iov[0].iov_base = &h;
                        iov[0].iov_len = sizeof(h);
                        struct msghdr mh {};
                        mh.msg_iov = iov;
                        mh.msg_iovlen = 1;
                        if (sendmsg(fd, &mh, MSG_NOSIGNAL) <= 0) dropClient("heartbeat failed");
                    }
                }
                continue;
            }
            panes.swap(pend_);
            hasPending_ = false;
            pendSideLocal = pendSide_;
        }
        if (client_.load() < 0) continue;
        const size_t paneBytes = (size_t)SRC_STRIDE * CAM_H;
        if (panes.size() != paneBytes * 2) continue;
        const int sendSide = pendSideLocal;

        // 直接发原始 YUYV：不转 RGB565、不降采样；YUV->RGB 与双线性缩放都在 GPU 做
        const uint8_t* payloadPtr = panes.data();
        size_t payloadBytes = paneBytes;
        int outW = CAM_W;
        if (sendSide == 3) {
            payloadBytes = paneBytes * 2;   // 左 + 右
            outW = CAM_W * 2;
        }

        BlindHeader h {};
        h.magic = blindproto::kMagic;
        h.width = (uint16_t)outW;
        h.height = (uint16_t)CAM_H;
        h.side = (uint8_t)sendSide;
        h.reserved[0] = 1;                  // 1 = YUYV 原始数据
        h.size = (uint32_t)payloadBytes;
        h.seq = seq_.fetch_add(1);

        int fd = client_.load();
        if (fd < 0) continue;
        const char* hp = (const char*)&h;
        size_t leftH = sizeof(h);
        const char* pp = (const char*)payloadPtr;
        size_t leftP = payloadBytes;
        bool ok = true;
        while (leftH > 0 || leftP > 0) {
            struct iovec iov[2];
            int cnt = 0;
            if (leftH > 0) { iov[cnt].iov_base = (void*)hp; iov[cnt].iov_len = leftH; cnt++; }
            if (leftP > 0) { iov[cnt].iov_base = (void*)pp; iov[cnt].iov_len = leftP; cnt++; }
            struct msghdr mh {};
            mh.msg_iov = iov;
            mh.msg_iovlen = cnt;
            ssize_t n = sendmsg(fd, &mh, MSG_NOSIGNAL);
            if (n <= 0) { ok = false; break; }
            size_t sent = (size_t)n;
            if (leftH > 0) {
                size_t take = sent < leftH ? sent : leftH;
                hp += take; leftH -= take; sent -= take;
            }
            if (sent > 0) { pp += sent; leftP -= sent; }
        }
        if (!ok) { dropClient("send failed"); continue; }
        framesSent_.fetch_add(1);
        if (framesSent_.load() % 100 == 1) {
            ALOGI("BlindShare: sent %llu frames", (unsigned long long)framesSent_.load());
        }
    }
}

}  // namespace evsproxy
