// SPDX-License-Identifier: GPL-3.0-or-later
#include "pipeline/cadence.h"

#include "check.h"

using namespace urdp;

namespace {

constexpr uint64_t kMs = 1'000'000ULL;
constexpr uint64_t kFrame = 16'666'667ULL;

// an even 60 fps: no gaps, nothing bunched
void test_even()
{
    Cadence c;
    for (uint64_t i = 0; i < 61; i++)
        c.add(1000 * kMs + i * kFrame);
    const auto s = c.take(200 * kMs);
    CHECK_EQ(s.intervals, 60u);
    CHECK_EQ(s.p50_ns, kFrame);
    CHECK_EQ(s.max_ns, kFrame);
    CHECK_EQ(s.gaps, 0u);
    CHECK_EQ(s.bunched, 0u);
    // taken: empty until more come
    CHECK_EQ(c.take(200 * kMs).intervals, 0u);
}

// 60 fps with one frame missing and one pair 1 ms apart: one gap, one
// bunched, the frame rate about the same
void test_jerks()
{
    Cadence c;
    uint64_t t = 1000 * kMs;
    for (int i = 0; i < 30; i++) {
        c.add(t);
        t += i == 10 ? 2 * kFrame : i == 20 ? 1 * kMs : kFrame;
    }
    const auto s = c.take(200 * kMs);
    CHECK_EQ(s.intervals, 29u);
    CHECK_EQ(s.p50_ns, kFrame);
    CHECK_EQ(s.min_ns, 1 * kMs);
    CHECK_EQ(s.max_ns, 2 * kFrame);
    CHECK_EQ(s.gaps, 1u);
    CHECK_EQ(s.bunched, 1u);
}

// edges: exactly 1.5 times and half are neither
void test_edges()
{
    Cadence c;
    uint64_t t = 1000 * kMs;
    for (int i = 0; i < 9; i++)
        c.add(t), t += 10 * kMs;
    c.add(t + 5 * kMs);   // 15 ms: 1.5 times, no gap
    c.add(t + 10 * kMs);  // 5 ms: half, not bunched
    auto s = c.take(200 * kMs);
    CHECK_EQ(s.p50_ns, 10 * kMs);
    CHECK_EQ(s.gaps, 0u);
    CHECK_EQ(s.bunched, 0u);
    c.add(t + 26 * kMs);  // 16 ms after: a gap
    c.add(t + 30 * kMs);  // 4 ms
    c.add(t + 40 * kMs);
    s = c.take(200 * kMs);
    CHECK_EQ(s.intervals, 3u);
}

// idle intervals (the picture standing) are left out; restart() and a
// clock going back start anew
void test_idle()
{
    Cadence c;
    c.add(1000 * kMs);
    c.add(1000 * kMs + kFrame);
    c.add(3000 * kMs);  // 2 s later: idle
    c.add(3000 * kMs + kFrame);
    c.restart();
    c.add(5000 * kMs);  // no interval
    c.add(4000 * kMs);  // back: no interval
    c.add(4000 * kMs + kFrame);
    const auto s = c.take(200 * kMs);
    CHECK_EQ(s.intervals, 3u);
    CHECK_EQ(s.gaps, 0u);
    CHECK_EQ(s.max_ns, kFrame);
}

// 144 fps asked: a source drawing 60 is no shortfall; 86 sent with frames
// waiting for the pipe is, said once, again after `repeat` periods, and
// once when the rate is kept again
void test_rate_watch()
{
    constexpr uint64_t k144 = 1'000'000'000ULL / 144;
    RateWatch w(3);
    CHECK(w.take(5.0, 300, 0, k144) == RateWatch::Say::Nothing);  // the source's 60 fps
    CHECK(w.take(5.0, 430, 120, k144) == RateWatch::Say::Short);
    CHECK(w.take(5.0, 430, 120, k144) == RateWatch::Say::Nothing);
    CHECK(w.take(5.0, 430, 120, k144) == RateWatch::Say::Nothing);
    CHECK(w.take(5.0, 430, 120, k144) == RateWatch::Say::Short);
    CHECK(w.take(5.0, 715, 3, k144) == RateWatch::Say::Kept);  // 143 fps: kept
    CHECK(w.take(5.0, 715, 3, k144) == RateWatch::Say::Nothing);
    CHECK(w.take(5.0, 300, 0, 0) == RateWatch::Say::Nothing);  // no rate known
}

}  // namespace

int main()
{
    test_even();
    test_jerks();
    test_edges();
    test_idle();
    test_rate_watch();
    return test_result();
}
