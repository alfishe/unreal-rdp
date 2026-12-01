// SPDX-License-Identifier: GPL-3.0-or-later
// One pending deadline on its own thread: at that CLOCK_MONOTONIC time it
// hands the function to a sink (PipeWireStream: posts it to its loop).
//
// Not a PipeWire loop timer: the pacer's deadline is kept off the capture
// loop, so that it goes off on time whatever the loop is doing, and the
// loop only runs the function (LoopMailbox). The pacer's timer once went
// off a frame late on every frame: the loop slept on each buffer
// (settle_queue.h: why it no longer does).
#pragma once

#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <thread>

namespace urdp {

class DeadlineTimer
{
public:
    using Sink = std::function<void(std::function<void()>)>;
    explicit DeadlineTimer(Sink sink);
    ~DeadlineTimer();
    DeadlineTimer(const DeadlineTimer&) = delete;
    DeadlineTimer& operator=(const DeadlineTimer&) = delete;

    // fn goes to the sink at mono_ns (at once if that has passed); replaces
    // a pending one. Any thread.
    void set(uint64_t mono_ns, std::function<void()> fn);
    // Drops a pending one. Any thread.
    void cancel();
    // Drops a pending one and ends the thread; nothing goes to the sink
    // after it returns. Not from the sink.
    void stop();

private:
    void run();
    Sink sink_;
    std::mutex mu_;
    std::condition_variable cv_;
    uint64_t due_ns_ = 0;
    std::function<void()> fn_;
    bool stop_ = false;
    std::thread thread_;
};

}  // namespace urdp
