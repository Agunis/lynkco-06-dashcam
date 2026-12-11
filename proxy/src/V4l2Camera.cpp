// V4l2Camera.cpp — 直采 /dev/video6cif，实现 IEvsCamera
#include "V4l2Camera.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cutils/native_handle.h>
#include <log/log.h>

namespace evsproxy {

namespace {

// ---- 魔改 208 字节 v4l2_format (MPLANE) ----
struct v4l2_format_magic {
    uint32_t type;
    uint32_t pad0;
    uint32_t width;
    uint32_t height;
    uint32_t pixelformat;
    uint32_t field;
    uint32_t colorspace;
    uint32_t sizeimage;
    uint32_t bytesperline;
    uint8_t rest[172];
};
static_assert(sizeof(v4l2_format_magic) == 208, "must be 208");

struct v4l2_requestbuffers {
    uint32_t count;
    uint32_t type;
    uint32_t memory;
    uint32_t reserved[2];
};

struct v4l2_timecode {
    uint32_t type;
    uint32_t flags;
    uint8_t frames, seconds, minutes, hours;
    uint8_t userbits[4];
};

struct v4l2_plane {
    uint32_t bytesused;
    uint32_t length;
    union { uint32_t offset; uint64_t userptr; int fd; } m;
    uint32_t data_offset;
    uint32_t reserved[11];
};

struct v4l2_buffer {
    uint32_t index;
    uint32_t type;
    uint32_t bytesused;
    uint32_t flags;
    uint32_t field;
    int64_t timestamp_sec;
    int64_t timestamp_usec;
    struct v4l2_timecode timecode;
    uint32_t sequence;
    uint32_t memory;
    union { uint32_t offset; uint64_t userptr; struct v4l2_plane* planes; int fd; } m;
    uint32_t length;
    uint32_t reserved2;
    uint32_t reserved;
};

struct ion_allocation_data {
    uint64_t len;
    uint32_t heap_id_mask;
    uint32_t flags;
    uint32_t fd;
    uint32_t align;
};
static_assert(sizeof(ion_allocation_data) == 24, "ion alloc must be 24");

#define VIDIOC_S_FMT_MAGIC _IOWR('V', 5, struct v4l2_format_magic)
#define VIDIOC_REQBUFS _IOWR('V', 8, struct v4l2_requestbuffers)
#define VIDIOC_QBUF _IOWR('V', 15, struct v4l2_buffer)
#define VIDIOC_DQBUF _IOWR('V', 17, struct v4l2_buffer)
#define VIDIOC_STREAMON _IOW('V', 18, int)
#define VIDIOC_STREAMOFF _IOW('V', 19, int)
#define ION_IOC_ALLOC _IOWR('I', 0, struct ion_allocation_data)

constexpr int kTypeMplane = 9;
constexpr int kMemoryDmabuf = 4;
constexpr int kNBuf = 10;  // 池子上限：实际按 ion 分到多少就用多少（见下）

}  // namespace

V4l2Camera::V4l2Camera() = default;

V4l2Camera::~V4l2Camera() { close(); }

bool V4l2Camera::open(const std::string& dev) {
    fd_ = ::open(dev.c_str(), O_RDWR | O_NONBLOCK);
    if (fd_ < 0) {
        ALOGE("V4l2Camera: open %s failed: %s", dev.c_str(), strerror(errno));
        return false;
    }

    v4l2_format_magic f{};
    f.type = kTypeMplane;
    f.width = 1280;
    f.height = 3200;
    f.pixelformat = 0x59565955;  // UYVY
    f.field = 1;
    if (ioctl(fd_, VIDIOC_S_FMT_MAGIC, &f) != 0) {
        ALOGE("V4l2Camera: S_FMT failed: %s", strerror(errno));
        close();
        return false;
    }
    width_ = f.width;
    height_ = f.height;
    stride_ = f.bytesperline ? f.bytesperline : width_ * 2;
    sizeImage_ = f.sizeimage ? f.sizeimage : width_ * height_ * 2;
    ALOGI("V4l2Camera: S_FMT %ux%u stride=%u size=%u", width_, height_, stride_, sizeImage_);

    ionFd_ = ::open("/dev/ion", O_RDWR);
    if (ionFd_ < 0) {
        ALOGE("V4l2Camera: open /dev/ion failed: %s", strerror(errno));
        close();
        return false;
    }

    const uint64_t alen = (sizeImage_ + 0xfff) & ~0xfffULL;
    ionFds_.assign(kNBuf, -1);
    maps_.assign(kNBuf, MAP_FAILED);
    lens_.assign(kNBuf, 0);
    int got = 0;
    for (int i = 0; i < kNBuf; i++) {
        ion_allocation_data d{};
        d.len = alen;
        d.heap_id_mask = 0x100;  // CMA heap
        d.flags = 4;
        if (ioctl(ionFd_, ION_IOC_ALLOC, &d) != 0) {
            d = {};
            d.len = alen;
            d.heap_id_mask = 0x1;  // system heap
            d.flags = 4;
            if (ioctl(ionFd_, ION_IOC_ALLOC, &d) != 0) {
                // 池子加大后不能因为"多要的那几块"分不到就让整个引擎起不来：
                // 已经拿到 >=4 块就降级继续，不够 4 块才算失败。
                if (got >= 4) {
                    ALOGW("V4l2Camera: ion alloc stopped at %d buffers (wanted %d): %s",
                          got, kNBuf, strerror(errno));
                    break;
                }
                ALOGE("V4l2Camera: ion alloc[%d] failed: %s", i, strerror(errno));
                close();
                return false;
            }
        }
        ionFds_[i] = d.fd;
        lens_[i] = (uint32_t)d.len;
        maps_[i] = mmap(nullptr, d.len, PROT_READ | PROT_WRITE, MAP_SHARED, d.fd, 0);
        if (maps_[i] == MAP_FAILED) {
            if (got >= 4) {
                ALOGW("V4l2Camera: mmap[%d] failed, keeping %d buffers", i, got);
                ionFds_[i] = -1;
                lens_[i] = 0;
                ::close(d.fd);
                break;
            }
            ALOGE("V4l2Camera: mmap[%d] failed", i);
            close();
            return false;
        }
        got++;
    }
    if (got < (int)kNBuf) {
        ionFds_.resize(got);
        maps_.resize(got);
        lens_.resize(got);
    }
    nBuf_ = (uint32_t)got;
    free_.assign(nBuf_, true);
    ALOGI("V4l2Camera: %u buffers x %llu KB (wanted %d)", nBuf_,
          (unsigned long long)(alen / 1024), kNBuf);

    v4l2_requestbuffers rb{};
    rb.count = nBuf_;
    rb.type = kTypeMplane;
    rb.memory = kMemoryDmabuf;
    if (ioctl(fd_, VIDIOC_REQBUFS, &rb) != 0) {
        ALOGE("V4l2Camera: REQBUFS failed: %s", strerror(errno));
        close();
        return false;
    }
    // 驱动可能不给这么多（有的版本会向下取整）：以它实际接受的为准，
    // 否则后面 QBUF 会拿不存在的 index 报 EINVAL。
    if (rb.count == 0 || rb.count > nBuf_) {
        ALOGE("V4l2Camera: REQBUFS returned %u buffers (want %u)", rb.count, nBuf_);
        close();
        return false;
    }
    if (rb.count != nBuf_) {
        ALOGW("V4l2Camera: driver capped buffers to %u (asked %u)", rb.count, nBuf_);
        nBuf_ = rb.count;
        free_.assign(nBuf_, true);
        ionFds_.resize(nBuf_);
        maps_.resize(nBuf_);
        lens_.resize(nBuf_);
    }

    for (uint32_t i = 0; i < nBuf_; i++) {
        v4l2_plane pl{};
        pl.length = lens_[i];
        pl.m.fd = ionFds_[i];
        v4l2_buffer b{};
        b.index = i;
        b.type = kTypeMplane;
        b.memory = kMemoryDmabuf;
        b.m.planes = &pl;
        b.length = 1;
        if (ioctl(fd_, VIDIOC_QBUF, &b) != 0) {
            ALOGE("V4l2Camera: QBUF[%d] failed: %s", i, strerror(errno));
        }
    }
    ALOGI("V4l2Camera: ready (%d buffers of %u)", kNBuf, lens_[0]);
    share_.start();
    blind_.start();
    return true;
}

void V4l2Camera::close() {
    running_.store(false);
    cv_.notify_all();
    if (worker_.joinable()) worker_.join();
    if (fd_ >= 0) {
        int type = kTypeMplane;
        ioctl(fd_, VIDIOC_STREAMOFF, &type);
        ::close(fd_);
        fd_ = -1;
    }
    for (size_t i = 0; i < maps_.size(); i++) {
        if (maps_[i] != nullptr && maps_[i] != MAP_FAILED) munmap(maps_[i], lens_[i]);
        if (i < ionFds_.size() && ionFds_[i] >= 0) ::close(ionFds_[i]);
    }
    maps_.clear();
    ionFds_.clear();
    lens_.clear();
    if (ionFd_ >= 0) {
        ::close(ionFd_);
        ionFd_ = -1;
    }
}

Return<void> V4l2Camera::getCameraInfo(getCameraInfo_cb cb) {
    CameraDesc desc{};
    desc.cameraId = "avm";
    desc.vendorFlags = 0;
    cb(desc);
    return Void();
}

Return<EvsResult> V4l2Camera::setMaxFramesInFlight(uint32_t) { return EvsResult::OK; }

Return<EvsResult> V4l2Camera::startVideoStream(const android::sp<IEvsCameraStream>& stream) {
    if (fd_ < 0) return EvsResult::UNDERLYING_SERVICE_ERROR;
    std::lock_guard<std::mutex> lk(mu_);
    if (running_.load()) return EvsResult::OK;
    stream_ = stream;
    running_.store(true);
    int type = kTypeMplane;
    if (ioctl(fd_, VIDIOC_STREAMON, &type) != 0) {
        ALOGE("V4l2Camera: STREAMON failed: %s", strerror(errno));
        running_.store(false);
        return EvsResult::UNDERLYING_SERVICE_ERROR;
    }
    worker_ = std::thread([this] { captureLoop(); });
    ALOGI("V4l2Camera: stream started");
    return EvsResult::OK;
}

Return<void> V4l2Camera::stopVideoStream() {
    running_.store(false);
    cv_.notify_all();
    if (worker_.joinable()) worker_.join();
    if (fd_ >= 0) {
        int type = kTypeMplane;
        ioctl(fd_, VIDIOC_STREAMOFF, &type);
    }
    std::lock_guard<std::mutex> lk(mu_);
    stream_.clear();
    ALOGI("V4l2Camera: stream stopped");
    return Void();
}

bool V4l2Camera::restartCapture() {
    if (fd_ < 0) return false;   // 相机没打开，重开流无从谈起（算"失败"，不是"不支持"）
    bool wasRunning = running_.exchange(false);
    cv_.notify_all();
    if (worker_.joinable()) worker_.join();
    int type = kTypeMplane;
    if (ioctl(fd_, VIDIOC_STREAMOFF, &type) != 0) {
        ALOGW("V4l2Camera: restartCapture STREAMOFF failed: %s", strerror(errno));
    }
    // 池重置：STREAMOFF 之后驱动把队列全清空，这里把所有 buffer 重新入队。
    // （调用方会先 hub 重置记账，所以"在途"的旧投递已经作废，全部可回收。）
    {
        std::lock_guard<std::mutex> lk(mu_);
        inFlight_.clear();
        for (size_t i = 0; i < free_.size(); i++) free_[i] = true;
    }
    int requeued = 0;
    for (size_t i = 0; i < lens_.size(); i++) {
        v4l2_plane pl{};
        pl.length = lens_[i];
        pl.m.fd = ionFds_[i];
        v4l2_buffer b{};
        b.index = (uint32_t)i;
        b.type = kTypeMplane;
        b.memory = kMemoryDmabuf;
        b.m.planes = &pl;
        b.length = 1;
        if (ioctl(fd_, VIDIOC_QBUF, &b) == 0) requeued++;
    }
    if (!wasRunning) {
        ALOGI("V4l2Camera: restartCapture while stopped, %d buffers queued", requeued);
        return true;   // 流本来就没在跑，buffer 已重新入队（保持旧行为）
    }
    if (ioctl(fd_, VIDIOC_STREAMON, &type) != 0) {
        ALOGE("V4l2Camera: restartCapture STREAMON failed: %s", strerror(errno));
        return false;
    }
    running_.store(true);
    worker_ = std::thread([this] { captureLoop(); });
    ALOGI("V4l2Camera: capture restarted (soft), %d buffers queued", requeued);
    return true;
}

Return<void> V4l2Camera::doneWithFrame(const BufferDesc& buffer) {
    int idx = -1;
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (auto it = inFlight_.begin(); it != inFlight_.end(); ++it) {
            if (it->first == buffer.bufferId) {
                idx = it->second;
                inFlight_.erase(it);
                break;
            }
        }
    }
    if (idx < 0) return Void();
    v4l2_plane pl{};
    pl.length = lens_[idx];
    pl.m.fd = ionFds_[idx];
    v4l2_buffer b{};
    b.index = idx;
    b.type = kTypeMplane;
    b.memory = kMemoryDmabuf;
    b.m.planes = &pl;
    b.length = 1;
    if (ioctl(fd_, VIDIOC_QBUF, &b) != 0) {
        ALOGW("V4l2Camera: re-QBUF[%d] failed: %s", idx, strerror(errno));
    }
    {
        std::lock_guard<std::mutex> lk(mu_);
        free_[idx] = true;
    }
    return Void();
}

Return<int32_t> V4l2Camera::getExtendedInfo(uint32_t id) {
    // 360 每秒轮询这两个：0x0 是 cameraInfo（0x2f = 四路在线），0x12 目前恒 0
    if (id == 0x0) return 0x2f;
    if (id == 0x12) return 0;
    return 0;
}

Return<EvsResult> V4l2Camera::setExtendedInfo(uint32_t id, int32_t v) {
    ALOGI("V4l2Camera: setExtendedInfo(0x%x, %d)", id, v);
    return EvsResult::OK;
}

void V4l2Camera::captureLoop() {
    ALOGI("V4l2Camera: capture loop enter");
    while (running_.load()) {
        v4l2_plane pl{};
        v4l2_buffer b{};
        b.type = kTypeMplane;
        b.memory = kMemoryDmabuf;
        b.m.planes = &pl;
        b.length = 1;
        int r = ioctl(fd_, VIDIOC_DQBUF, &b);
        if (r != 0) {
            if (errno == EAGAIN) {
                std::unique_lock<std::mutex> lk(mu_);
                cv_.wait_for(lk, std::chrono::milliseconds(5));
                continue;
            }
            ALOGW("V4l2Camera: DQBUF failed: %s", strerror(errno));
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        }
        int64_t tsUs = b.timestamp_sec * 1000000LL + b.timestamp_usec;
        deliverOne((int)b.index, b.sequence, tsUs);
        if ((++poolLogCounter_ % 500) == 0) {
            int inflightN, freeN;
            {
                std::lock_guard<std::mutex> lk(mu_);
                inflightN = (int)inFlight_.size();
                freeN = 0;
                for (size_t i = 0; i < free_.size(); i++) if (free_[i]) freeN++;
            }
            ALOGI("V4l2Camera: pool free=%d inflight=%d total=%zu", freeN, inflightN, lens_.size());
        }
    }
    ALOGI("V4l2Camera: capture loop exit");
}

void V4l2Camera::deliverOne(int idx, uint32_t seq, int64_t tsUs) {
    android::sp<IEvsCameraStream> sink;
    uint32_t id;
    {
        std::lock_guard<std::mutex> lk(mu_);
        sink = stream_;
        free_[idx] = false;
        id = nextBufferId_++;
        inFlight_.emplace_back(id, idx);
    }
    if (sink == nullptr) {
        // 没有客户端：直接把 buffer 还给驱动
        {
            std::lock_guard<std::mutex> lk(mu_);
            for (auto it = inFlight_.begin(); it != inFlight_.end(); ++it) {
                if (it->second == idx) { inFlight_.erase(it); break; }
            }
            free_[idx] = true;
        }
        v4l2_plane pl{};
        pl.length = lens_[idx];
        pl.m.fd = ionFds_[idx];
        v4l2_buffer b{};
        b.index = idx;
        b.type = kTypeMplane;
        b.memory = kMemoryDmabuf;
        b.m.planes = &pl;
        b.length = 1;
        ioctl(fd_, VIDIOC_QBUF, &b);
        return;
    }

    native_handle_t* nh = native_handle_create(1, 0);
    if (nh == nullptr) return;
    nh->data[0] = ionFds_[idx];

    BufferDesc desc{};
    desc.width = width_;
    desc.height = height_;
    desc.stride = stride_ / 2;   // EVS 的 stride 是像素
    desc.pixelSize = 2;          // YUYV
    desc.format = 0x14;          // HAL_PIXEL_FORMAT_YCBCR_422_I
    desc.usage = 0;
    desc.bufferId = id;
    desc.memHandle = nh;
    sink->deliverFrame(desc);
    // 顺手喂共享内存预览（内部限速 8fps，无客户端时直接返回）
    // 全景帧带 64 字节厂商帧头（前 32 字节全 0）：不跳过的话每行左边会混进上一行
    // （另一路相机）的尾巴，App 实时预览里就是各路左侧多一条 / 后路镜像后在右侧。
    const uint8_t* panoPtr = (const uint8_t*)maps_[idx];
    bool zeroHead = true;
    for (int i = 0; i < 32; i++) {
        if (panoPtr[i] != 0) { zeroHead = false; break; }
    }
    if (zeroHead) panoPtr += 64;
    share_.submit(panoPtr, stride_, tsUs);
    blind_.submit(panoPtr, stride_, tsUs);
    native_handle_delete(nh);
    (void)seq;
}

}  // namespace evsproxy
