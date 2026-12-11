// StreamHub.h — 一帧多发：异步投递版（方案 A）
//
// 厂商 HAL 只允许一个消费者；代理自己当"那一个消费者"，再把同一份 BufferDesc
// 分发给 N 个客户端（360 / 记录仪 / 倒车影像）。
//
// 关键设计（1.2.x）：
//   * 零拷贝：不做像素拷贝，只传 BufferDesc（bufferId 引用计数）
//   * **异步投递**：broadcast 只在 HAL 线程里"入队"，每个客户端有自己的投递线程；
//     任何客户端慢都只影响自己，厂商 HAL 的投递线程永不被客户端阻塞
//   * 队列深度：厂商客户端 2，我们自己的客户端 1（只保最新帧）
//   * 队列满：丢最旧并立即归还引用（不会泄漏）
//   * 看门狗：客户端迟迟不归还时兜底回收（只回收我们自己的，厂商的绝不动）
//   * 启动期让路：后端流启动后的前 100 帧只投厂商客户端
#pragma once

#include <android/hardware/automotive/evs/1.0/IEvsCameraStream.h>
#include <android/hardware/automotive/evs/1.0/types.h>

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

namespace evsproxy {

using android::hardware::automotive::evs::V1_0::BufferDesc;
using android::hardware::automotive::evs::V1_0::IEvsCameraStream;

class StreamHub;

// 客户端进程死亡时自动摘除，避免 buffer 引用计数被僵尸客户端卡住
class ClientDeathRecipient : public android::hardware::hidl_death_recipient {
  public:
    ClientDeathRecipient(StreamHub* hub, const android::sp<IEvsCameraStream>& client)
        : hub_(hub), client_(client) {}
    void serviceDied(uint64_t cookie, const android::wp<android::hidl::base::V1_0::IBase>& who) override;

  private:
    StreamHub* hub_;
    android::sp<IEvsCameraStream> client_;
};

class StreamHub {
  public:
    using AllDoneFn = std::function<void(const BufferDesc&)>;

    explicit StreamHub(AllDoneFn onAllDone) : onAllDone_(std::move(onAllDone)) {}

    void addClient(const android::sp<IEvsCameraStream>& client, bool isDashcam = false,
                   int callerPid = -1);
    // waitInflight=true 时等这个客户端正在进行的投递归零再返回（stopVideoStream 用）。
    void removeClient(const android::sp<IEvsCameraStream>& client, bool waitInflight = true);

    size_t clientCount() const;
    // 厂商客户端数（总数 - 我们自己的），永远从实时列表算，不会泄漏
    size_t vendorCount() const;
    bool empty() const { return clientCount() == 0; }

    // 后端来一帧 -> 入队（每个客户端一条独立队列，HAL 线程只做入队）
    void broadcast(const BufferDesc& buffer);

    // 看门狗：客户端迟迟不归还的投递强制回收，避免后端 buffer 耗尽停流（360 黑屏）
    void reapStale();

    // 某个客户端用完一帧
    void release(const BufferDesc& buffer);

    // 后端相机重开（releaseCamera/acquireCamera）后调用：
    // 旧的 bufferId 和引用计数都失效，清掉，避免 bufsInFlight 越滚越大。
    void resetVendorState();

    // 后端流（重新）启动时调用：重置"启动期让路"的帧计数。
    void notifyStreamRestart();

    // 客户端异常退出/卡死时，强制把某客户端持有的帧全部释放
    void dropClientBuffers(const android::sp<IEvsCameraStream>& client);

    struct Stats {
        uint64_t frames = 0;       // broadcast 的帧数
        uint64_t drops = 0;        // 因为无人接收而直接归还的帧
        uint64_t forced = 0;       // 看门狗强制归还次数
        uint64_t skipped = 0;      // 慢客户端 / 启动窗口跳过的帧数
        uint64_t queueDrops = 0;   // 队列满丢弃的帧数
    };
    Stats stats() const;

  private:
    struct ClientState {
        android::sp<IEvsCameraStream> stream;
        bool isDashcam = false;
        int pid = -1;

        std::deque<BufferDesc> queue;       // 待投递（bufferId 已是投递 id）
        std::condition_variable cv;         // 与该 queue 配合（等 mutex_）
        std::thread th;                     // 投递线程
        bool stop = false;
        bool dead = false;
        int inflight = 0;                   // 已交给客户端、尚未 doneWithFrame
        size_t cap = 2;                     // 队列深度
        int skipLeft = 0;                   // 慢客户端跳过计数
        int64_t slowMs = -1;                // 上一次投递耗时（-1 = 未知）
    };

    void deliveryLoop(ClientState* c);
    size_t vendorCountLocked() const;
    // 持锁时调用：归还一条投递的引用；需要还给后端的 buffer 收集到 toReturn
    void releaseLocked(const BufferDesc& buffer, std::vector<BufferDesc>& toReturn);

    mutable std::mutex mutex_;
    std::condition_variable inflightCv_;   // 某客户端 inflight 归零时唤醒 removeClient
    std::vector<std::shared_ptr<ClientState>> clients_;
    std::map<IEvsCameraStream*, std::shared_ptr<ClientState>> byStream_;
    std::map<IEvsCameraStream*, android::sp<ClientDeathRecipient>> deathRecipients_;

    std::map<uint32_t, uint32_t> deliveryToVendor_;              // 投递id -> 厂商 bufferId
    std::map<uint32_t, IEvsCameraStream*> deliveryOwner_;        // 投递id -> 客户端
    std::map<uint32_t, int64_t> deliveryNs_;                     // 投递id -> 真正投递时刻（0=还在队列）
    std::map<uint32_t, BufferDesc> vendorBufs_;                  // 厂商 bufferId -> 原始描述
    std::map<uint32_t, int> vendorRefs_;                         // 厂商 bufferId -> 未归还投递数

    AllDoneFn onAllDone_;
    Stats stats_;
    uint32_t nextDeliveryId_ = 1;
    int64_t framesSinceRestart_ = 0;
};

}  // namespace evsproxy
