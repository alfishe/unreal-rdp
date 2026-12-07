// SPDX-License-Identifier: GPL-3.0-or-later
#include <algorithm>
#include <deque>
#include <vector>

#include "check.h"
#include "pipeline/flow_control.h"

using urdp::FlowControl;

constexpr uint64_t kMs = 1'000'000;

static FlowControl::Config config()
{
    FlowControl::Config c;
    c.min_in_flight = 2;
    c.max_in_flight = 16;
    c.frame_interval_ns = 7 * kMs;
    c.rtt_window_ns = 2000 * kMs;
    return c;
}

static void test_starts_at_minimum()
{
    FlowControl fc(config());
    CHECK(fc.may_submit());
    fc.on_submit(0);
    CHECK(fc.may_submit());
    fc.on_submit(0);
    CHECK(!fc.may_submit());
    CHECK_EQ(fc.in_flight(), 2);
}

static void test_limit_follows_round_trip()
{
    FlowControl fc(config());
    uint32_t id = fc.on_submit(0);
    CHECK(fc.on_ack(id, 49 * kMs));  // 49 ms at 7 ms per frame: 7 + 1
    CHECK_EQ(fc.limit(), 8);
    CHECK_EQ(fc.min_rtt_ns(), 49 * kMs);

    // a slower sample does not raise the limit; the minimum counts
    id = fc.on_submit(100 * kMs);
    CHECK(fc.on_ack(id, 200 * kMs));
    CHECK_EQ(fc.limit(), 8);
}

static void test_limit_is_clamped()
{
    FlowControl fc(config());
    uint32_t id = fc.on_submit(0);
    fc.on_ack(id, 1 * kMs);  // LAN: 1 + 1, raised to the minimum
    CHECK_EQ(fc.limit(), 2);

    FlowControl slow(config());
    id = slow.on_submit(0);
    slow.on_ack(id, 500 * kMs);
    CHECK_EQ(slow.limit(), 16);
}

static void test_old_samples_expire()
{
    FlowControl fc(config());
    uint32_t id = fc.on_submit(0);
    fc.on_ack(id, 10 * kMs);  // 10 ms: limit 3
    CHECK_EQ(fc.limit(), 3);
    id = fc.on_submit(3000 * kMs);
    fc.on_ack(id, 3070 * kMs);  // 70 ms, the 10 ms sample is older than 2 s
    CHECK_EQ(fc.limit(), 11);
}

static void test_ack_covers_older_frames()
{
    FlowControl fc(config());
    fc.on_submit(0);
    fc.on_submit(0);
    const uint32_t third = fc.on_submit(0);
    CHECK_EQ(fc.in_flight(), 3);
    CHECK(fc.on_ack(third, 5 * kMs));
    CHECK_EQ(fc.in_flight(), 0);
    CHECK(!fc.on_ack(third, 6 * kMs));  // already gone
    CHECK(!fc.on_ack(12345, 6 * kMs));
}

static void test_suspended_acks()
{
    FlowControl fc(config());
    fc.on_submit(0);
    fc.on_submit(0);
    CHECK(!fc.may_submit());
    fc.set_acks_suspended(true);
    CHECK(fc.may_submit());
    fc.on_submit(0);
    CHECK_EQ(fc.in_flight(), 0);
    fc.set_acks_suspended(false);
    CHECK(fc.may_submit());
}

static void test_reset()
{
    FlowControl fc(config());
    uint32_t id = fc.on_submit(0);
    fc.on_ack(id, 100 * kMs);
    fc.on_submit(0);
    fc.reset();
    CHECK_EQ(fc.in_flight(), 0);
    CHECK_EQ(fc.limit(), 2);
    CHECK_EQ(fc.min_rtt_ns(), 0u);
}

static void test_configure_and_delivery()
{
    FlowControl::Config c1 = config();
    c1.max_in_flight = 2;  // the pipe stays full
    FlowControl fc(c1);
    // the pipe full (2 of 2): acks show how fast the client takes frames
    const uint32_t a = fc.on_submit(0);
    fc.on_submit(0);
    uint64_t rtt = 0;
    CHECK(fc.on_ack(a, 30 * kMs, &rtt) && rtt == 30 * kMs);
    CHECK_EQ(fc.delivery_interval_ns(), 0u);  // one ack: no spacing yet
    const uint32_t c = fc.on_submit(31 * kMs);
    fc.on_submit(31 * kMs);
    CHECK(fc.on_ack(c, 48 * kMs, &rtt) && rtt == 17 * kMs);
    CHECK(fc.delivery_interval_ns() > 0);
    // an unknown frame
    CHECK(!fc.on_ack(12345, 50 * kMs, &rtt));
    // new settings: applied, and everything starts over
    FlowControl::Config c2 = config();
    c2.min_in_flight = 3;
    fc.configure(c2);
    CHECK_EQ(fc.in_flight(), 0);
    CHECK_EQ(fc.limit(), 3);
    CHECK_EQ(fc.delivery_interval_ns(), 0u);
    fc.on_submit(60 * kMs);
    fc.on_submit(60 * kMs);
    CHECK(fc.may_submit());
}

static void test_probe_drains_the_pipe()
{
    FlowControl::Config c = config();
    c.probe_interval_ns = 1000 * kMs;
    c.rtt_window_ns = 10000 * kMs;
    FlowControl fc(c);
    uint32_t id = fc.on_submit(0);  // alone: a clean sample
    fc.on_ack(id, 20 * kMs);
    CHECK_EQ(fc.limit(), 4);  // 20 ms at 7 ms: 3 + 1

    // keep the pipe busy without it ever draining
    uint64_t t = 30 * kMs;
    std::deque<uint32_t> q;
    q.push_back(fc.on_submit(t));
    q.push_back(fc.on_submit(t));
    while (t < 1010 * kMs) {  // the first frame at 30 ms went alone: probe after 1037 ms
        t += 7 * kMs;
        fc.on_ack(q.front(), t);
        q.pop_front();
        CHECK(fc.may_submit());
        q.push_back(fc.on_submit(t));
        CHECK(!fc.probing());
    }
    // no unqueued sample for over a second: the next submit starts a probe
    t = 1050 * kMs;
    fc.on_ack(q.front(), t);
    q.pop_front();
    q.push_back(fc.on_submit(t));
    CHECK(fc.probing());
    CHECK(!fc.may_submit());
    while (!q.empty()) {
        t += 7 * kMs;
        fc.on_ack(q.front(), t);
        q.pop_front();
        CHECK(fc.probing());
        CHECK_EQ(fc.may_submit(), q.empty());
    }
    id = fc.on_submit(t);  // the probe frame goes alone
    CHECK(!fc.may_submit());
    fc.on_ack(id, t + 20 * kMs);
    CHECK(!fc.probing());
    CHECK(fc.may_submit());
}

// Event simulation: source frames every source_ns (the newest one held
// until the flow control lets it go), encoded in enc_ns plus
// up to enc_jitter_ns (frames leave in order; bimodal: plus either 0 or
// all of it, like an encoder another session uses at times), network
// delay one way, a client that decodes one frame per client_ns.
struct SimResult
{
    int max_limit = 0;
    uint64_t max_rtt_ns = 0;  // over the second half
    double out_fps = 0;
};

static SimResult simulate(uint64_t source_ns, uint64_t client_ns, uint64_t one_way_ns,
                          uint64_t duration_ns, uint64_t enc_ns = 0, uint64_t enc_jitter_ns = 0,
                          bool bimodal = false)
{
    uint32_t rnd = 1;
    uint64_t last_sent = 0;
    std::deque<std::pair<uint64_t, uint32_t>> sends;  // (encoded and sent, id)
    FlowControl fc(FlowControl::Config{});
    struct InFlight
    {
        uint32_t id;
        uint64_t sent;
        uint64_t arrive;
    };
    std::deque<InFlight> net;
    uint64_t client_free = 0;
    std::deque<std::pair<uint64_t, uint32_t>> acks;  // (arrival at server, id)
    SimResult r;
    uint64_t sent_frames_second_half = 0;
    uint64_t next_frame = 0;
    bool held = false;
    for (uint64_t t = 0; t < duration_ns; t += 100'000) {
        while (!sends.empty() && sends.front().first <= t) {
            fc.on_sent(sends.front().second, t);
            sends.pop_front();
        }
        while (!acks.empty() && acks.front().first <= t) {
            fc.on_ack(acks.front().second, t);
            acks.pop_front();
        }
        while (!net.empty() && net.front().arrive <= t) {
            // decoded in order, one at a time
            const uint64_t start = std::max(client_free, net.front().arrive);
            client_free = start + client_ns;
            const uint64_t ack_at = client_free + one_way_ns;
            acks.push_back({ack_at, net.front().id});
            if (t > duration_ns / 2)
                r.max_rtt_ns = std::max(r.max_rtt_ns, ack_at - net.front().sent);
            net.pop_front();
        }
        if (t >= next_frame) {
            next_frame += source_ns;
            held = true;  // the newest frame waits for the flow control
        }
        {
            // a held frame goes as soon as the flow control lets it (an
            // ack), like Pipeline::submit_held()
            if (held && fc.may_submit()) {
                held = false;
                const uint32_t id = fc.on_submit(t);
                rnd = rnd * 1103515245 + 12345;
                const uint64_t jitter = !enc_jitter_ns ? 0
                                        : bimodal    ? ((rnd >> 12) & 1) * enc_jitter_ns
                                                     : (rnd >> 8) % enc_jitter_ns;
                last_sent = std::max(last_sent, t + enc_ns + jitter);
                sends.push_back({last_sent, id});
                net.push_back({id, t, last_sent + one_way_ns});
                if (t > duration_ns / 2)
                    sent_frames_second_half++;
            }
        }
        r.max_limit = std::max(r.max_limit, fc.limit());
    }
    r.out_fps = static_cast<double>(sent_frames_second_half) / (static_cast<double>(duration_ns / 2) / 1e9);
    return r;
}

// Regression: a client slower than the source (57 fps vs 128 fps) made the
// limit climb to the maximum and the round trip to 260 ms, because queued
// round trips fed the limit.
static void test_slow_client_does_not_inflate_the_queue()
{
    const SimResult r = simulate(7'800'000, 17'500'000, 1 * kMs, 20'000 * kMs);
    CHECK(r.max_limit <= 4);
    CHECK(r.max_rtt_ns < 4 * 17'500'000ULL + 2 * kMs);
    CHECK(r.out_fps > 50.0);  // the client stays busy
}

static void test_fast_client_gets_the_source_rate()
{
    // 144 Hz source, 3 ms decode, 20 ms one way (WAN)
    const SimResult r = simulate(6'944'444, 3 * kMs, 20 * kMs, 20'000 * kMs);
    CHECK(r.out_fps > 135.0);
    CHECK(r.max_rtt_ns < 60 * kMs);
}

// Regression: 4K at 120 Hz with the encoder taking 5 or 20 ms (another
// session using it at times), a client decoding in 6 ms on a LAN, got
// ~72 fps. The limit came from the shortest round trip, which had the
// fastest encoding in it, so two frames in flight had to cover trips of
// 25 ms; and the ack spacing of that full pipe then looked like a slow
// client and kept the limit there.
static void test_encode_time_is_not_a_slow_client()
{
    SimResult r = simulate(8'333'333, 6 * kMs, kMs / 2, 20'000 * kMs, 5 * kMs, 15 * kMs, true);
    CHECK(r.out_fps > 115.0);
    CHECK(r.max_rtt_ns < 45 * kMs);
    r = simulate(8'333'333, 0, 3 * kMs, 20'000 * kMs, 5 * kMs, 15 * kMs, true);
    CHECK(r.out_fps > 115.0);
    r = simulate(8'333'333, 6 * kMs, kMs / 2, 20'000 * kMs, 7 * kMs, 13 * kMs);
    CHECK(r.out_fps > 115.0);
    // a slow client behind the same encoder still gets no queue
    const SimResult s = simulate(8'333'333, 17'500'000, kMs / 2, 20'000 * kMs, 5 * kMs, 15 * kMs, true);
    CHECK(s.out_fps > 50.0);
    CHECK(s.max_rtt_ns < 3 * 17'500'000ULL + 25 * kMs);
}

// Regression: FreeRDP 3.33 takes 23 ms for an AVC444 frame (1280x720): the
// client is the bottleneck, its decode time is in the base round trip
// already, and the frame of slack on top of it only waited at the client:
// three in flight, acks after 67 ms where two give the same 43 fps.
static void test_slow_client_gets_no_slack_frame()
{
    for (const uint64_t enc : {2 * kMs, 8 * kMs}) {
        const SimResult r = simulate(16'666'667, 23 * kMs, kMs / 2, 20'000 * kMs, enc, 2 * kMs);
        CHECK(r.out_fps > 42.0);
        CHECK(r.max_rtt_ns < 2 * 23 * kMs + enc + 6 * kMs);
    }
}

// A frame the encoder failed is never sent: forgotten, it holds no place in
// flight (else three failed frames stopped every frame after them).
static void test_forget()
{
    FlowControl fc(FlowControl::Config{});
    const int limit = fc.limit();
    std::vector<uint32_t> ids;
    for (int i = 0; i < limit; i++)
        ids.push_back(fc.on_submit(uint64_t(i + 1) * kMs));
    CHECK(!fc.may_submit());
    fc.forget(ids.back());
    CHECK(fc.in_flight() == limit - 1);
    CHECK(fc.may_submit());
    fc.forget(12345);  // unknown: nothing
    CHECK(fc.in_flight() == limit - 1);
    CHECK(!fc.on_ack(ids.back(), 100 * kMs));
}

int main()
{
    test_starts_at_minimum();
    test_limit_follows_round_trip();
    test_limit_is_clamped();
    test_old_samples_expire();
    test_ack_covers_older_frames();
    test_suspended_acks();
    test_reset();
    test_configure_and_delivery();
    test_probe_drains_the_pipe();
    test_slow_client_does_not_inflate_the_queue();
    test_fast_client_gets_the_source_rate();
    test_encode_time_is_not_a_slow_client();
    test_slow_client_gets_no_slack_frame();
    test_forget();
    return test_result();
}
