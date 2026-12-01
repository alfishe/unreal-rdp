// SPDX-License-Identifier: GPL-3.0-or-later
#include "capture/settle_queue.h"

#include <algorithm>
#include <set>

#include "check.h"

using namespace urdp;

namespace {

constexpr uint64_t kMs = 1'000'000ULL;
constexpr uint64_t kT0 = 1'000'000 * kMs;

void* B(int i)
{
    return reinterpret_cast<void*>(static_cast<uintptr_t>(0x1000 + i));
}

bool has(const std::vector<void*>& v, void* b)
{
    return std::find(v.begin(), v.end(), b) != v.end();
}

// settled on arrival (fences, or no settle): used at once, nothing kept
void test_settled()
{
    SettleQueue q;
    const auto a = q.arrive(B(1), kT0, kT0);
    CHECK(a.use == B(1));
    CHECK(a.give_back.empty());
    CHECK_EQ(a.timer_ns, 0u);
    CHECK_EQ(q.kept(), 0u);
}

// one buffer: kept, the timer at its settle time, used then
void test_one()
{
    SettleQueue q;
    auto a = q.arrive(B(1), kT0 + 4 * kMs, kT0);
    CHECK(a.use == nullptr);
    CHECK_EQ(a.timer_ns, kT0 + 4 * kMs);
    CHECK_EQ(q.kept(), 1u);
    a = q.fire(kT0 + 3 * kMs);  // early: again at the time
    CHECK(a.use == nullptr);
    CHECK_EQ(a.timer_ns, kT0 + 4 * kMs);
    a = q.fire(kT0 + 4 * kMs);
    CHECK(a.use == B(1));
    CHECK_EQ(a.timer_ns, 0u);
    CHECK_EQ(q.kept(), 0u);
}

// an app faster than settle (300 fps, 4 ms): frames still go, about one
// per settle time, each settled, every buffer given back or used once, at
// most two kept (the reason: replacing the pending one starved it)
void test_fast_app()
{
    SettleQueue q;
    const uint64_t step = 3'333'333;
    uint64_t timer = 0;
    int used = 0;
    std::set<void*> seen;
    std::multiset<void*> out;
    std::vector<uint64_t> due(1000);
    auto apply = [&](const SettleQueue::Actions& a, uint64_t now) {
        if (a.use) {
            used++;
            out.insert(a.use);
            const int i = static_cast<int>(reinterpret_cast<uintptr_t>(a.use) - 0x1000);
            CHECK(due[i] <= now);
        }
        for (void* b : a.give_back)
            out.insert(b);
        if (a.timer_ns)
            timer = a.timer_ns;
        CHECK(q.kept() <= 2);
    };
    uint64_t now = kT0;
    for (int i = 0; i < 300; i++) {
        const uint64_t at = kT0 + static_cast<uint64_t>(i) * step;
        while (timer && timer <= at) {
            now = timer;
            timer = 0;
            apply(q.fire(now), now);
        }
        now = at;
        due[i] = at + 4 * kMs;
        apply(q.arrive(B(i), due[i], now), now);
    }
    while (timer) {
        now = timer;
        timer = 0;
        apply(q.fire(now), now);
    }
    CHECK(used >= 240);  // 1 s: no starvation (one per 4 ms is 250)
    CHECK_EQ(out.size(), 300u);  // each buffer once
    CHECK_EQ(std::set<void*>(out.begin(), out.end()).size(), 300u);
    CHECK_EQ(q.kept(), 0u);
}

// a newer one replaces the newest, not the pending one; when the pending
// one settles and the newest has too, the newest goes
void test_newest()
{
    SettleQueue q;
    q.arrive(B(1), kT0 + 4 * kMs, kT0);
    auto a = q.arrive(B(2), kT0 + 5 * kMs, kT0 + 1 * kMs);
    CHECK(a.use == nullptr && a.give_back.empty());
    a = q.arrive(B(3), kT0 + 6 * kMs, kT0 + 2 * kMs);
    CHECK(a.give_back.size() == 1 && a.give_back[0] == B(2));
    a = q.fire(kT0 + 6 * kMs);  // late timer: both settled
    CHECK(a.use == B(3));
    CHECK(has(a.give_back, B(1)));
    CHECK_EQ(q.kept(), 0u);
}

// a timer that has not run yet when a buffer comes: the pending one goes
// first, with that arrival
void test_late_timer()
{
    SettleQueue q;
    q.arrive(B(1), kT0 + 4 * kMs, kT0);
    const auto a = q.arrive(B(2), kT0 + 9 * kMs, kT0 + 5 * kMs);
    CHECK(a.use == B(1));
    CHECK_EQ(a.timer_ns, kT0 + 9 * kMs);
    CHECK_EQ(q.kept(), 1u);
}

// removed buffers are forgotten; clear() gives back what is kept
void test_remove_clear()
{
    SettleQueue q;
    q.arrive(B(1), kT0 + 4 * kMs, kT0);
    q.arrive(B(2), kT0 + 5 * kMs, kT0 + 1 * kMs);
    q.remove(B(1));
    CHECK_EQ(q.kept(), 1u);
    auto a = q.fire(kT0 + 5 * kMs);
    CHECK(a.use == B(2));
    CHECK(a.give_back.empty());
    q.arrive(B(3), kT0 + 9 * kMs, kT0 + 6 * kMs);
    q.arrive(B(4), kT0 + 10 * kMs, kT0 + 7 * kMs);
    const auto v = q.clear();
    CHECK(v.size() == 2 && has(v, B(3)) && has(v, B(4)));
    CHECK_EQ(q.kept(), 0u);
    CHECK(q.fire(kT0 + 20 * kMs).use == nullptr);
}

}  // namespace

int main()
{
    test_settled();
    test_one();
    test_fast_app();
    test_newest();
    test_late_timer();
    test_remove_clear();
    return test_result();
}
