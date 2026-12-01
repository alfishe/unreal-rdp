// SPDX-License-Identifier: GPL-3.0-or-later
// Running code on a PipeWire thread loop's thread from other threads.
//
// Not by pw_loop_invoke: its queue is a ring buffer with a single writer
// (PipeWire 1.0, spa/plugins/support/loop.c), and PipeWire itself writes
// into it from another thread without the thread loop's lock (pw_stream's
// data loop queues every process() on the main loop). A write of ours from
// a third thread can then corrupt the queue, and the loop calls garbage
// ("urdp-capture segfault"), whatever lock we hold.
//
// LoopMailbox keeps its own queue under its own mutex, and wakes the loop by
// an event source (an eventfd write, safe from any thread).
#pragma once

#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>

struct pw_thread_loop;
struct spa_source;

namespace urdp {

class LoopMailbox
{
public:
    LoopMailbox() = default;
    ~LoopMailbox() { close(); }
    LoopMailbox(const LoopMailbox&) = delete;
    LoopMailbox& operator=(const LoopMailbox&) = delete;

    // Attaches to a started loop. Any thread; false if it cannot.
    bool open(pw_thread_loop* loop);
    // Detaches; what is still queued is dropped without running, and
    // callers waiting in call() for it return false. Call before stopping
    // the loop. Any thread (also the loop's).
    void close();

    // Runs fn on the loop's thread and returns at once; run right away when
    // already on that thread. Dropped when not open. Any thread.
    void post(std::function<void()> fn);
    // Runs fn on the loop's thread and waits for it; run right away when
    // already on that thread. False if it did not run (not open, or closed
    // before it started). Any thread except a callback of another loop
    // waiting on this one; the caller must not hold the loop's lock.
    bool call(const std::function<void()>& fn);

    // Functions run so far (tests).
    unsigned long long delivered() const;

private:
    enum class State { Queued, Running, Done, Dropped };
    struct Item
    {
        std::function<void()> fn;
        State* state = nullptr;  // call(): the waiter's, under mu_
    };
    static void on_event(void* data, uint64_t count);
    void drain();

    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::deque<Item> queue_;
    pw_thread_loop* loop_ = nullptr;
    spa_source* event_ = nullptr;
    unsigned long long delivered_ = 0;
};

}  // namespace urdp
