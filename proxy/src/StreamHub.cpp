#include "StreamHub.h"
#include "Uptime.h"

#include <chrono>
#include <log/log.h>

namespace evsproxy {

static int64_t nowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

void ClientDeathRecipient::serviceDied(
    uint64_t /*cookie*/, const android::wp<android::hidl::base::V1_0::IBase>& /*who*/) {
    ALOGW("StreamHub: client died, removing");
    hub_->removeClient(client_, /*waitInflight=*/false);
}

// ============================ 客户端管理 ============================

void StreamHub::addClient(const android::sp<IEvsCameraStream>& client, bool isDashcam,
                          int callerPid) {
    if (client == nullptr) return;
    std::vector<std::shared_ptr<ClientState>> replaced;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& st : clients_) {
            if (st->stream == client) return;  // 同一客户端重复 startVideoStream，忽略
        }
        // 同一进程重连：把旧客户端摘掉（evsrenderengine 失败重试时不销毁旧流）
        for (auto it = clients_.begin(); it != clients_.end();) {
            auto& st = *it;
            if (st->pid == callerPid && st->stream != client && callerPid > 0) {
                ALOGI("StreamHub: replaced stale client from pid %d", callerPid);
                if (st->stream) {
                    byStream_.erase(st->stream.get());
                    deathRecipients_.erase(st->stream.get());
                }
                st->stop = true;
                st->dead = true;
                replaced.push_back(st);
                it = clients_.erase(it);
            } else {
                ++it;
            }
        }
        // 上限保护：客户端异常重连可能会堆积
        constexpr size_t kMaxClients = 8;
        if (clients_.size() >= kMaxClients) {
            ALOGW("StreamHub: too many clients (%zu), dropping oldest", clients_.size());
            auto victim = clients_.front();
            if (victim->stream) {
                byStream_.erase(victim->stream.get());
                deathRecipients_.erase(victim->stream.get());
            }
            victim->stop = true;
            victim->dead = true;
            replaced.push_back(victim);
            clients_.erase(clients_.begin());
        }

        auto st = std::make_shared<ClientState>();
        st->stream = client;
        st->isDashcam = isDashcam;
        st->pid = callerPid;
        st->cap = isDashcam ? 1 : 2;
        clients_.push_back(st);
        byStream_[client.get()] = st;
        st->th = std::thread([this, c = st.get()] { deliveryLoop(c); });
        ALOGI("StreamHub: client added, total=%zu (dashcam=%d pid=%d)",
              clients_.size(), isDashcam ? 1 : 0, callerPid);
    }
    // 被替换的客户端：通知退出并回收（join 不能持锁）
    for (auto& st : replaced) {
        st->cv.notify_all();
        if (st->th.joinable()) st->th.join();
    }
    android::sp<ClientDeathRecipient> recipient = new ClientDeathRecipient(this, client);
    if (client->linkToDeath(recipient, 0).withDefault(false)) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (byStream_.count(client.get())) deathRecipients_[client.get()] = recipient;
    }
}

void StreamHub::removeClient(const android::sp<IEvsCameraStream>& client, bool waitInflight) {
    if (client == nullptr) return;
    std::shared_ptr<ClientState> st;
    std::vector<BufferDesc> toReturn;
    {
        std::unique_lock<std::mutex> lock(mutex_);
        auto it = byStream_.find(client.get());
        if (it == byStream_.end()) return;
        st = it->second;
        byStream_.erase(it);
        auto dr = deathRecipients_.find(client.get());
        if (dr != deathRecipients_.end()) {
            client->unlinkToDeath(dr->second);
            deathRecipients_.erase(dr);
        }
        for (auto it2 = clients_.begin(); it2 != clients_.end(); ++it2) {
            if (*it2 == st) {
                clients_.erase(it2);
                break;
            }
        }
        st->stop = true;
        for (auto& v : st->queue) releaseLocked(v, toReturn);
        st->queue.clear();
    }
    st->cv.notify_all();
    if (st->th.joinable()) st->th.join();
    for (auto& b : toReturn) {
        if (onAllDone_) onAllDone_(b);
    }
    if (waitInflight) {
        std::unique_lock<std::mutex> lock(mutex_);
        inflightCv_.wait_for(lock, std::chrono::seconds(1), [&] { return st->inflight == 0; });
    }
    ALOGI("StreamHub: client removed, total=%zu", clientCount());
}

size_t StreamHub::vendorCountLocked() const {
    size_t n = 0;
    for (const auto& st : clients_) {
        if (!st->isDashcam) n++;
    }
    return n;
}

size_t StreamHub::vendorCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return vendorCountLocked();
}

size_t StreamHub::clientCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return clients_.size();
}

// ============================ 投递线程 ============================

void StreamHub::deliveryLoop(ClientState* c) {
    for (;;) {
        BufferDesc view;
        {
            std::unique_lock<std::mutex> lk(mutex_);
            c->cv.wait(lk, [&] { return c->stop || !c->queue.empty(); });
            if (c->stop && c->queue.empty()) return;
            view = c->queue.front();
            c->queue.pop_front();
            deliveryNs_[view.bufferId] = nowNs();   // 真正投递的时刻（看门狗从这里算）
            c->inflight++;
        }
        int64_t t0 = nowNs();
        auto r = c->stream->deliverFrame(view);
        int64_t costMs = (nowNs() - t0) / 1000000;
        {
            std::lock_guard<std::mutex> lk(mutex_);
            if (--c->inflight <= 0) {
                c->inflight = 0;
                inflightCv_.notify_all();
            }
            if (!r.isOk()) {
                ALOGW("StreamHub: deliverFrame failed (%s), dropping client",
                      r.description().c_str());
                c->dead = true;
                c->stop = true;
                c->cv.notify_all();
                return;
            }
            c->slowMs = costMs;
            if (costMs > 80) {
                c->skipLeft = 3;
                static int64_t lastWarn = 0;
                if (nowNs() - lastWarn > 2000000000LL) {
                    lastWarn = nowNs();
                    ALOGW("StreamHub: client slow (%lldms), skipping 3 frames", (long long)costMs);
                }
            }
        }
    }
}

// ============================ 分发 ============================

void StreamHub::broadcast(const BufferDesc& buffer) {
    // 收集需要还给后端的 buffer 和要 join 的线程，锁外统一处理
    std::vector<BufferDesc> toReturn;
    std::vector<std::shared_ptr<ClientState>> dead;

    reapStale();

    {
        std::lock_guard<std::mutex> lock(mutex_);
        stats_.frames++;
        if (stats_.frames % 500 == 1) {
            ALOGI("StreamHub: broadcast #%llu clients=%zu vendor=%d drops=%llu skipped=%llu "
                  "forced=%llu qdrop=%llu bufsInFlight=%zu",
                  (unsigned long long)stats_.frames, clients_.size(),
                  (int)vendorCountLocked(), (unsigned long long)stats_.drops,
                  (unsigned long long)stats_.skipped, (unsigned long long)stats_.forced,
                  (unsigned long long)stats_.queueDrops, vendorBufs_.size());
        }

        // 清理已死的客户端（deliveryFrame 失败 / 进程死亡后由线程标记）
        for (auto it = clients_.begin(); it != clients_.end();) {
            auto& st = *it;
            if (st->dead) {
                if (st->stream) {
                    byStream_.erase(st->stream.get());
                    deathRecipients_.erase(st->stream.get());
                }
                for (auto& v : st->queue) releaseLocked(v, toReturn);
                st->queue.clear();
                dead.push_back(st);
                it = clients_.erase(it);
            } else {
                ++it;
            }
        }

        if (clients_.empty()) {
            stats_.drops++;
            toReturn.push_back(buffer);
        } else {
            // 启动期让路：后端流（重新）启动后的前 100 帧只投厂商客户端。
            constexpr int64_t kStartupHoldFrames = 100;
            framesSinceRestart_++;
            static bool bootHoldLogged = false;
            bool startupHold = framesSinceRestart_ <= kStartupHoldFrames;
            bool bootHold =
                startupHold || ((proxyUptimeSec() < 60) && (vendorCountLocked() == 0));
            if (bootHold && !bootHoldLogged) {
                bootHoldLogged = true;
                ALOGI("[t=%llds] StreamHub: startup hold, dashcam paused for first %lld frames "
                      "(vendor=%zu)",
                      (long long)proxyUptimeSec(), (long long)kStartupHoldFrames,
                      vendorCountLocked());
            } else if (!bootHold && bootHoldLogged) {
                bootHoldLogged = false;
                ALOGI("[t=%llds] StreamHub: boot hold released (vendor=%zu)",
                      (long long)proxyUptimeSec(), vendorCountLocked());
            }

            int nDeliver = 0;
            for (auto& st : clients_) {
                if (st->stop) continue;
                if (bootHold && st->isDashcam) {
                    stats_.skipped++;
                    continue;
                }
                // 我们自己的客户端上一帧投递 > 30ms：这一帧直接不投，把 HAL 线程还给 360
                if (st->isDashcam && st->slowMs > 30) {
                    st->skipLeft = 2;
                    st->slowMs = 0;
                    stats_.skipped++;
                    continue;
                }
                if (st->skipLeft > 0) {
                    st->skipLeft--;
                    stats_.skipped++;
                    continue;
                }

                uint32_t id = nextDeliveryId_++;
                if (nextDeliveryId_ == 0) nextDeliveryId_ = 1;
                deliveryToVendor_[id] = buffer.bufferId;
                deliveryOwner_[id] = st->stream.get();
                deliveryNs_[id] = 0;   // 入队，还没真正投递

                BufferDesc view = buffer;
                view.bufferId = id;
                nDeliver++;

                if (st->queue.size() >= st->cap) {
                    // 队列满：丢最旧并立即归还引用
                    BufferDesc old = st->queue.front();
                    st->queue.pop_front();
                    releaseLocked(old, toReturn);
                    stats_.queueDrops++;
                }
                st->queue.push_back(view);
                st->cv.notify_one();
            }

            if (nDeliver == 0) {
                stats_.drops++;
                toReturn.push_back(buffer);
            } else {
                // 引用计数按"真正产生的投递数"加（被跳过的不算，否则会永久泄漏）
                auto& refs = vendorRefs_[buffer.bufferId];
                if (refs == 0) vendorBufs_[buffer.bufferId] = buffer;
                refs += nDeliver;

                if (vendorBufs_.size() >= 5 && stats_.frames % 100 == 1) {
                    ALOGW("StreamHub: vendor buffers in flight=%zu (pool ~6), clients=%zu",
                          vendorBufs_.size(), clients_.size());
                }
            }
        }
    }

    for (auto& st : dead) {
        st->cv.notify_all();
        if (st->th.joinable()) st->th.join();
    }
    for (auto& b : toReturn) {
        if (onAllDone_) onAllDone_(b);
    }
}

// ============================ 归还 / 回收 ============================

void StreamHub::releaseLocked(const BufferDesc& buffer, std::vector<BufferDesc>& toReturn) {
    auto d = deliveryToVendor_.find(buffer.bufferId);
    if (d == deliveryToVendor_.end()) return;   // 未知或重复归还
    uint32_t vendorId = d->second;
    deliveryOwner_.erase(buffer.bufferId);
    deliveryToVendor_.erase(d);
    deliveryNs_.erase(buffer.bufferId);

    auto r = vendorRefs_.find(vendorId);
    if (r == vendorRefs_.end()) return;
    if (--r->second <= 0) {
        auto b = vendorBufs_.find(vendorId);
        if (b != vendorBufs_.end()) {
            toReturn.push_back(b->second);
            vendorBufs_.erase(b);
        }
        vendorRefs_.erase(r);
    }
}

void StreamHub::release(const BufferDesc& buffer) {
    std::vector<BufferDesc> toReturn;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        releaseLocked(buffer, toReturn);
    }
    for (auto& b : toReturn) {
        if (onAllDone_) onAllDone_(b);
    }
}

void StreamHub::reapStale() {
    const int64_t now = nowNs();
    std::vector<BufferDesc> toReturn;
    size_t reaped = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto it = deliveryNs_.begin(); it != deliveryNs_.end();) {
            uint32_t id = it->first;
            if (it->second == 0) {          // 还在队列里，没投出去
                ++it;
                continue;
            }
            auto owner = deliveryOwner_.find(id);
            bool ours = false;
            if (owner != deliveryOwner_.end() && owner->second != nullptr) {
                auto st = byStream_.find(owner->second);
                ours = (st != byStream_.end()) && st->second->isDashcam;
            }
            if (!ours) {
                // 厂商客户端的 buffer 绝不提前收回，否则 360 收到 unexpected buffer 会断开
                ++it;
                continue;
            }
            // buffer 池紧张（>=5 在用）时 300ms 回收；否则 1.2s
            int64_t limit = (vendorBufs_.size() >= 5) ? 300000000LL : 1200000000LL;
            if (now - it->second < limit) {
                ++it;
                continue;
            }
            auto d = deliveryToVendor_.find(id);
            uint32_t vendorId = (d != deliveryToVendor_.end()) ? d->second : 0;
            if (d != deliveryToVendor_.end()) deliveryToVendor_.erase(d);
            if (owner != deliveryOwner_.end()) deliveryOwner_.erase(owner);
            it = deliveryNs_.erase(it);
            if (vendorId != 0) {
                auto r = vendorRefs_.find(vendorId);
                if (r != vendorRefs_.end() && --r->second <= 0) {
                    auto b = vendorBufs_.find(vendorId);
                    if (b != vendorBufs_.end()) {
                        toReturn.push_back(b->second);
                        vendorBufs_.erase(b);
                    }
                    vendorRefs_.erase(r);
                }
            }
            reaped++;
        }
        stats_.forced += reaped;
    }
    for (auto& b : toReturn) {
        if (onAllDone_) onAllDone_(b);
    }
    if (reaped > 0) {
        ALOGW("StreamHub: reaped %zu stale deliveries (total=%llu), backend buffer returned early",
              reaped, (unsigned long long)stats_.forced);
    }
}

void StreamHub::dropClientBuffers(const android::sp<IEvsCameraStream>& client) {
    if (client == nullptr) return;
    std::vector<BufferDesc> toReturn;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto it = deliveryToVendor_.begin(); it != deliveryToVendor_.end();) {
            auto owner = deliveryOwner_.find(it->first);
            if (owner == deliveryOwner_.end() || owner->second != client.get()) {
                ++it;
                continue;
            }
            uint32_t vid = it->first;
            uint32_t vendorId = it->second;
            deliveryOwner_.erase(owner);
            deliveryToVendor_.erase(it++);
            deliveryNs_.erase(vid);
            auto r = vendorRefs_.find(vendorId);
            if (r != vendorRefs_.end()) {
                if (--r->second <= 0) {
                    auto b = vendorBufs_.find(vendorId);
                    if (b != vendorBufs_.end()) {
                        toReturn.push_back(b->second);
                        vendorBufs_.erase(b);
                    }
                    vendorRefs_.erase(r);
                }
            }
        }
        stats_.forced++;
    }
    for (auto& b : toReturn) {
        if (onAllDone_) onAllDone_(b);
    }
}

void StreamHub::resetVendorState() {
    std::vector<BufferDesc> toReturn;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto& st : clients_) {
            for (auto& v : st->queue) releaseLocked(v, toReturn);
            st->queue.clear();
        }
        size_t bufs = vendorBufs_.size();
        vendorRefs_.clear();
        vendorBufs_.clear();
        deliveryToVendor_.clear();
        deliveryOwner_.clear();
        deliveryNs_.clear();
        ALOGI("[t=%llds] StreamHub: vendor buffer state reset (dropped %zu tracked buffers)",
              (long long)proxyUptimeSec(), bufs);
    }
    for (auto& b : toReturn) {
        if (onAllDone_) onAllDone_(b);
    }
}

void StreamHub::notifyStreamRestart() {
    std::lock_guard<std::mutex> lock(mutex_);
    framesSinceRestart_ = 0;
}

StreamHub::Stats StreamHub::stats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return stats_;
}

}  // namespace evsproxy
