// SPDX-License-Identifier: GPL-3.0-or-later
// Runs a ClipBridge on its own thread ("urdp-clip"): the events of the RDP
// channel and of the desktop come from their threads through post(), in
// order; the bridge's calls on ClipDesktop (which block on the desktop's
// pipes) never hold up the connection. tick() runs once a second.
#pragma once

#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>

#include "clip/clip_bridge.h"

namespace urdp {

class ClipThread
{
public:
    using Event = std::function<void(ClipBridge&)>;

    // Queued at most (a client that floods the channel loses what is over)
    static constexpr size_t kMaxEvents = 4096;
    static constexpr size_t kMaxQueuedBytes = 2 * kMaxClipBytes;

    // cfg.now_ms defaults to a monotonic clock
    ClipThread(ClipDesktop* desktop, ClipWire* wire, ClipBridge::Config cfg);
    // Runs what is queued, then the bridge goes (failing the pastes still
    // waiting) and the thread ends
    ~ClipThread();
    ClipThread(const ClipThread&) = delete;
    ClipThread& operator=(const ClipThread&) = delete;

    // Any thread; bytes: the size of the data the event holds. False (and
    // dropped) when the queue is full.
    bool post(Event e, size_t bytes = 0);

private:
    void run();

    ClipBridge bridge_;
    std::mutex mu_;
    std::condition_variable cv_;
    struct Item
    {
        Event e;
        size_t bytes;
    };
    std::deque<Item> q_;
    size_t queued_bytes_ = 0;
    bool stop_ = false;
    std::thread thread_;
};

}  // namespace urdp
