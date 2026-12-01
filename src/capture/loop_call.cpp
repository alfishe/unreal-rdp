// SPDX-License-Identifier: GPL-3.0-or-later
#include "capture/loop_call.h"

#include <pipewire/pipewire.h>

namespace urdp {

bool LoopMailbox::open(pw_thread_loop* loop)
{
    close();
    if (!loop)
        return false;
    const bool on_loop = pw_thread_loop_in_thread(loop);
    if (!on_loop)
        pw_thread_loop_lock(loop);
    spa_source* ev = pw_loop_add_event(pw_thread_loop_get_loop(loop), &LoopMailbox::on_event, this);
    if (!on_loop)
        pw_thread_loop_unlock(loop);
    if (!ev)
        return false;
    std::lock_guard<std::mutex> g(mu_);
    loop_ = loop;
    event_ = ev;
    return true;
}

void LoopMailbox::close()
{
    pw_thread_loop* loop;
    spa_source* ev;
    std::deque<Item> dropped;
    {
        std::lock_guard<std::mutex> g(mu_);
        if (!loop_)
            return;
        loop = loop_;
        ev = event_;
        loop_ = nullptr;
        event_ = nullptr;
        dropped.swap(queue_);
        for (Item& it : dropped)
            if (it.state)
                *it.state = State::Dropped;
    }
    cv_.notify_all();
    // No signal comes any more (post() signals under mu_, while open). A
    // drain() in progress runs with the loop's lock held: wait for it, then
    // remove the source so that no drain() follows.
    const bool on_loop = pw_thread_loop_in_thread(loop);
    if (!on_loop)
        pw_thread_loop_lock(loop);
    pw_loop_destroy_source(pw_thread_loop_get_loop(loop), ev);
    if (!on_loop)
        pw_thread_loop_unlock(loop);
    // the dropped functions are destroyed here, outside every lock
}

void LoopMailbox::post(std::function<void()> fn)
{
    std::unique_lock<std::mutex> g(mu_);
    if (!loop_ || !fn)
        return;
    if (pw_thread_loop_in_thread(loop_)) {
        g.unlock();
        fn();
        g.lock();
        delivered_++;
        return;
    }
    queue_.push_back(Item{std::move(fn), nullptr});
    pw_loop_signal_event(pw_thread_loop_get_loop(loop_), event_);
}

bool LoopMailbox::call(const std::function<void()>& fn)
{
    std::unique_lock<std::mutex> g(mu_);
    if (!loop_)
        return false;
    if (pw_thread_loop_in_thread(loop_)) {
        g.unlock();
        fn();
        g.lock();
        delivered_++;
        return true;
    }
    State state = State::Queued;
    // refers to fn and state: both live until the wait below is over, and
    // once Running the loop thread finishes it even if closed meanwhile
    queue_.push_back(Item{[&fn] { fn(); }, &state});
    pw_loop_signal_event(pw_thread_loop_get_loop(loop_), event_);
    cv_.wait(g, [&] { return state == State::Done || state == State::Dropped; });
    return state == State::Done;
}

unsigned long long LoopMailbox::delivered() const
{
    std::lock_guard<std::mutex> g(mu_);
    return delivered_;
}

void LoopMailbox::on_event(void* data, uint64_t)
{
    static_cast<LoopMailbox*>(data)->drain();
}

void LoopMailbox::drain()
{
    // One at a time, so that close() can drop what has not started.
    for (;;) {
        Item it;
        {
            std::lock_guard<std::mutex> g(mu_);
            if (queue_.empty())
                return;
            it = std::move(queue_.front());
            queue_.pop_front();
            if (it.state)
                *it.state = State::Running;
        }
        it.fn();
        {
            std::lock_guard<std::mutex> g(mu_);
            delivered_++;
            if (it.state)
                *it.state = State::Done;
        }
        if (it.state)
            cv_.notify_all();
    }
}

}  // namespace urdp
