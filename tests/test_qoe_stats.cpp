// SPDX-License-Identifier: GPL-3.0-or-later
#include <cmath>

#include "check.h"
#include "pipeline/qoe_stats.h"

using urdp::QoeStats;

namespace {

constexpr uint64_t kMs = 1'000'000;

bool near(double a, double b) { return std::fabs(a - b) < 0.01; }

void test_empty()
{
    QoeStats q;
    const auto s = q.take();
    CHECK_EQ(s.frames, 0u);
    CHECK_EQ(s.unmatched, 0u);
    CHECK(s.end_screen_max_ms == 0 && s.delay_var_p95_ms == 0);
}

void test_values()
{
    QoeStats q;
    // ten frames 10 ms apart; the client takes each 3 ms after we sent it,
    // frame 7 waited 20 ms longer in the network
    for (uint32_t i = 1; i <= 10; i++) {
        const uint64_t sent = 1000 * kMs + i * 10 * kMs;
        q.on_sent(i, sent);
        const uint32_t ts = static_cast<uint32_t>(500 + i * 10 + (i == 7 ? 20 : 0));
        q.on_qoe(i, ts, static_cast<uint16_t>(i), static_cast<uint16_t>(10 * i));
    }
    const auto s = q.take();
    CHECK_EQ(s.frames, 10u);
    CHECK_EQ(s.unmatched, 0u);
    CHECK(near(s.start_end_p50_ms, 6));  // index round(0.5 * 9) = 5 of 1..10
    CHECK(near(s.start_end_p95_ms, 10));
    CHECK(near(s.end_screen_p50_ms, 60));
    CHECK(near(s.end_screen_max_ms, 100));
    CHECK(near(s.delay_var_p50_ms, 0));
    CHECK(near(s.delay_var_p95_ms, 20));
    // a new period
    const auto t = q.take();
    CHECK_EQ(t.frames, 0u);
}

void test_unmatched_and_once()
{
    QoeStats q;
    q.on_sent(1, 10 * kMs);
    q.on_qoe(1, 100, 1, 1);
    q.on_qoe(1, 101, 1, 1);  // again: no longer known
    q.on_qoe(99, 102, 1, 1);  // never sent
    const auto s = q.take();
    CHECK_EQ(s.frames, 3u);
    CHECK_EQ(s.unmatched, 2u);
}

void test_timestamp_wraps()
{
    QoeStats q;
    // the client's clock passes 2^32 ms between two frames sent 10 ms apart
    q.on_sent(1, 100 * kMs);
    q.on_sent(2, 110 * kMs);
    q.on_qoe(1, 0xFFFFFFFBu, 0, 0);
    q.on_qoe(2, 5u, 0, 0);  // 10 ms later on the client too
    const auto s = q.take();
    CHECK(near(s.delay_var_p95_ms, 0));
    // and back, a reordered older one
    q.on_sent(3, 200 * kMs);
    q.on_sent(4, 210 * kMs);
    q.on_qoe(4, 105u, 0, 0);
    q.on_qoe(3, 95u, 0, 0);
    CHECK(near(q.take().delay_var_p95_ms, 0));
}

void test_sent_is_bounded()
{
    QoeStats q;
    // frames never acknowledged are forgotten
    for (uint32_t i = 0; i < 3 * QoeStats::kMaxSent; i++)
        q.on_sent(i, i * kMs);
    q.on_qoe(0, 1, 0, 0);  // forgotten
    q.on_qoe(3 * QoeStats::kMaxSent - 1, 1, 0, 0);  // still known
    const auto s = q.take();
    CHECK_EQ(s.frames, 2u);
    CHECK_EQ(s.unmatched, 1u);
}

}  // namespace

int main()
{
    test_empty();
    test_values();
    test_unmatched_and_once();
    test_timestamp_wraps();
    test_sent_is_bounded();
    return test_result();
}
