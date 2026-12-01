// SPDX-License-Identifier: GPL-3.0-or-later
#include "capture/deadline_timer.h"

#include <chrono>

#include "util/log.h"

namespace urdp {

DeadlineTimer::DeadlineTimer(Sink sink) : sink_(std::move(sink)), thread_([this] { run(); }) {}

DeadlineTimer::~DeadlineTimer()
{
    stop();
}

void DeadlineTimer::set(uint64_t mono_ns, std::function<void()> fn)
{
    {
        std::lock_guard lk(mu_);
        due_ns_ = mono_ns;
        fn_ = std::move(fn);
    }
    cv_.notify_all();
}

void DeadlineTimer::cancel()
{
    std::lock_guard lk(mu_);
    fn_ = nullptr;
}

void DeadlineTimer::stop()
{
    {
        std::lock_guard lk(mu_);
        if (stop_ && !thread_.joinable())
            return;
        stop_ = true;
        fn_ = nullptr;
    }
    cv_.notify_all();
    if (thread_.joinable())
        thread_.join();
}

void DeadlineTimer::run()
{
    std::unique_lock lk(mu_);
    while (!stop_) {
        if (!fn_) {
            cv_.wait(lk);
            continue;
        }
        const uint64_t now = now_ns();
        if (now < due_ns_) {
            // steady_clock is CLOCK_MONOTONIC on Linux, now_ns()'s clock
            const auto until = std::chrono::steady_clock::time_point(std::chrono::nanoseconds(due_ns_));
            cv_.wait_until(lk, until);
            continue;  // woken early, by a new deadline, or at it: look again
        }
        std::function<void()> fn = std::move(fn_);
        fn_ = nullptr;
        // the sink outside the lock (it may set another deadline); stop()
        // waits for it through join()
        lk.unlock();
        sink_(std::move(fn));
        lk.lock();
    }
}

}  // namespace urdp
