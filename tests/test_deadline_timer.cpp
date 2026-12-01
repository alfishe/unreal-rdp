// SPDX-License-Identifier: GPL-3.0-or-later
#include "capture/deadline_timer.h"

#include <atomic>
#include <chrono>
#include <thread>
#include <vector>

#include "check.h"
#include "util/log.h"

using namespace urdp;

namespace {

constexpr uint64_t kMs = 1'000'000ULL;

struct Fired
{
    std::mutex mu;
    std::vector<std::pair<int, uint64_t>> at;  // which, when
    void add(int which)
    {
        std::lock_guard lk(mu);
        at.push_back({which, now_ns()});
    }
    size_t size()
    {
        std::lock_guard lk(mu);
        return at.size();
    }
};

void sleep_ms(int ms)
{
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

// at its time, not before, and soon after (the reason it exists: a timer
// that ran only with the next event was a frame or more late)
void test_on_time()
{
    Fired f;
    DeadlineTimer t([&](std::function<void()> fn) { fn(); });
    for (int i = 0; i < 20; i++) {
        const uint64_t due = now_ns() + 5 * kMs;
        t.set(due, [&, i] { f.add(i); });
        sleep_ms(8);
        CHECK_EQ(f.size(), static_cast<size_t>(i + 1));
        if (f.size() == static_cast<size_t>(i + 1)) {
            const uint64_t at = f.at.back().second;
            CHECK(at >= due);
            CHECK(at - due < 2 * kMs);
        }
    }
}

// a later set() replaces a pending one; cancel() drops it; a time passed
// goes at once
void test_replace_cancel_past()
{
    Fired f;
    DeadlineTimer t([&](std::function<void()> fn) { fn(); });
    t.set(now_ns() + 10 * kMs, [&] { f.add(1); });
    t.set(now_ns() + 3 * kMs, [&] { f.add(2); });
    sleep_ms(20);
    CHECK_EQ(f.size(), 1u);
    CHECK(f.size() == 1 && f.at[0].first == 2);
    t.set(now_ns() + 5 * kMs, [&] { f.add(3); });
    t.cancel();
    sleep_ms(15);
    CHECK_EQ(f.size(), 1u);
    const uint64_t before = now_ns();
    t.set(before - 50 * kMs, [&] { f.add(4); });
    sleep_ms(5);
    CHECK_EQ(f.size(), 2u);
    if (f.size() == 2)
        CHECK(f.at[1].first == 4 && f.at[1].second - before < 3 * kMs);
}

// the sink may set the next deadline (the pacer's chain); stop() drops a
// pending one and nothing comes after it
void test_chain_and_stop()
{
    Fired f;
    DeadlineTimer* tp = nullptr;
    std::atomic<int> n{0};
    DeadlineTimer t([&](std::function<void()> fn) { fn(); });
    tp = &t;
    std::function<void()> step = [&] {
        f.add(n);
        if (++n < 5)
            tp->set(now_ns() + 2 * kMs, step);
    };
    t.set(now_ns() + 2 * kMs, step);
    sleep_ms(40);
    CHECK_EQ(f.size(), 5u);
    t.set(now_ns() + 20 * kMs, [&] { f.add(9); });
    t.stop();
    t.stop();  // twice: nothing
    sleep_ms(30);
    CHECK_EQ(f.size(), 5u);
}

}  // namespace

int main()
{
    test_on_time();
    test_replace_cancel_past();
    test_chain_and_stop();
    return test_result();
}
