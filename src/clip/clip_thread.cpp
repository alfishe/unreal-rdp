// SPDX-License-Identifier: GPL-3.0-or-later
#include "clip/clip_thread.h"

#include <pthread.h>

#include <chrono>

#include "util/log.h"

namespace urdp {

namespace {

ClipBridge::Config with_clock(ClipBridge::Config c)
{
    if (!c.now_ms)
        c.now_ms = [] {
            return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                             std::chrono::steady_clock::now().time_since_epoch())
                                             .count());
        };
    return c;
}

}  // namespace

ClipThread::ClipThread(ClipDesktop* desktop, ClipWire* wire, ClipBridge::Config cfg)
    : bridge_(desktop, wire, with_clock(std::move(cfg)))
{
    thread_ = std::thread([this] { run(); });
}

ClipThread::~ClipThread()
{
    {
        std::lock_guard lk(mu_);
        stop_ = true;
    }
    cv_.notify_all();
    if (thread_.joinable())
        thread_.join();
}

bool ClipThread::post(Event e, size_t bytes)
{
    {
        std::lock_guard lk(mu_);
        if (stop_ || q_.size() >= kMaxEvents || queued_bytes_ + bytes > kMaxQueuedBytes) {
            LOG_WARN("clipboard: too much queued, an event dropped");
            return false;
        }
        q_.push_back({std::move(e), bytes});
        queued_bytes_ += bytes;
    }
    cv_.notify_one();
    return true;
}

void ClipThread::run()
{
    pthread_setname_np(pthread_self(), "urdp-clip");
    auto next_tick = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    std::unique_lock lk(mu_);
    for (;;) {
        cv_.wait_until(lk, next_tick, [this] { return stop_ || !q_.empty(); });
        if (!q_.empty()) {
            Item it = std::move(q_.front());
            q_.pop_front();
            queued_bytes_ -= it.bytes;
            lk.unlock();
            it.e(bridge_);
            it = {};  // its data freed outside the lock
            lk.lock();
        } else if (stop_) {
            return;
        }
        if (std::chrono::steady_clock::now() >= next_tick) {
            lk.unlock();
            bridge_.tick();
            lk.lock();
            next_tick = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        }
    }
}

}  // namespace urdp
