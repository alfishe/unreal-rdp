// SPDX-License-Identifier: GPL-3.0-or-later
#include "pipeline/frame_pacer.h"

#include <algorithm>
#include <vector>

#include "rdp/vsync_channel.h"

#include <cstdlib>

#include "check.h"

using namespace urdp;

namespace {

constexpr uint64_t kSec = 1'000'000'000ULL;

// Frames come at `in_fps` with +-jitter_ns (deterministic pseudo random);
// a frame refused waits for due_ns() unless a newer one comes first (the
// newest wins). Returns frames sent in `secs` seconds.
int simulate(int out_fps, double in_fps, uint64_t jitter_ns, int secs)
{
    FramePacer p(out_fps);
    const uint64_t period = static_cast<uint64_t>(1e9 / in_fps);
    uint32_t rnd = 12345;
    int sent = 0;
    bool waiting = false;
    uint64_t due = 0;
    for (uint64_t k = 1; k * period < static_cast<uint64_t>(secs) * kSec; k++) {
        rnd = rnd * 1103515245 + 12345;
        const uint64_t j = jitter_ns ? (rnd >> 8) % (2 * jitter_ns) : jitter_ns;
        const uint64_t t = k * period + j - jitter_ns + kSec;
        if (waiting && due <= t && p.take(due)) {
            sent++;  // the held frame went at its time
            waiting = false;
        }
        if (p.take(t)) {
            sent++;
            waiting = false;
        } else {
            waiting = true;  // replaces whatever waited
            due = p.due_ns(t);
            CHECK(due > t && due <= t + p.interval_ns());
        }
    }
    return sent;
}

void test_jitter_loses_nothing()
{
    // a source at exactly the rate with +-1 ms jitter: every frame goes
    // (mutter's own limit lost ~20 % here)
    const int n = simulate(120, 120, 1'000'000, 10);
    CHECK(n >= 1195 && n <= 1201);
}

void test_ceiling()
{
    // a faster source: exactly the rate, no more
    int n = simulate(120, 233, 500'000, 10);
    CHECK(n >= 1195 && n <= 1201);
    n = simulate(60, 144, 0, 10);
    CHECK(n >= 595 && n <= 601);
}

void test_slower_source()
{
    // slower than the rate: every frame
    const int n = simulate(144, 90, 2'000'000, 10);
    CHECK(n >= 898 && n <= 901);
}

void test_basics()
{
    FramePacer p(100);  // 10 ms
    CHECK(p.interval_ns() == 10'000'000);
    CHECK(p.take(kSec));  // the first at once
    CHECK(!p.take(kSec + 4'000'000));
    CHECK(p.due_ns(kSec + 4'000'000) == kSec + 10'000'000);
    CHECK(p.take(kSec + 10'000'000));
    // late by 4 ms: the next may come 4 ms early
    CHECK(p.take(kSec + 24'000'000));
    CHECK(p.take(kSec + 30'000'000));
    // after a pause: at once, the next on the grid from before (kSec + 10
    // ms steps), at least half a period on
    CHECK(p.take(2 * kSec + 3'000'000));
    CHECK(!p.take(2 * kSec + 5'000'000));
    CHECK(p.due_ns(2 * kSec + 5'000'000) == 2 * kSec + 10'000'000);
    CHECK(p.take(2 * kSec + 10'000'000));
    CHECK(p.take(3 * kSec + 8'000'000));  // 2 ms before a grid point: the one after
    CHECK(p.due_ns(3 * kSec + 8'000'000) == 3 * kSec + 20'000'000);
    p.reset();
    CHECK(p.take(3 * kSec + 9'000'001));
    // time going backwards earns nothing
    CHECK(!p.take(kSec));
    p.set_fps(0);  // clamped to 1
    CHECK(p.interval_ns() == kSec);
}

}  // namespace

// a source always ahead (a frame waiting at every due time): frames go on
// a grid; shift() moves it later or earlier, the grid stays even after;
// nothing before the first frame
void test_shift()
{
    const uint64_t ms = 1'000'000ULL, iv = kSec / 60;
    FramePacer p(60);
    p.shift(5 * ms);  // not started: nothing
    const uint64_t t0 = 1000 * kSec;
    std::vector<uint64_t> sent;
    // a look every 0.1 ms from `from`, up to the first frame sent at or
    // after `to`: the shift comes right after a frame, as from the client
    uint64_t at = 0;
    auto run = [&](uint64_t from, uint64_t to) {
        for (uint64_t t = from;; t += 100'000)
            if (p.take(t)) {
                sent.push_back(t);
                if (t >= to) {
                    at = t + 100'000;
                    return;
                }
            }
    };
    run(t0, t0 + 100 * ms);
    CHECK(!sent.empty() && sent.front() == t0);
    const uint64_t last = sent.back();
    p.shift(3 * ms);
    run(at, t0 + 200 * ms);
    // the first after the shift: a period and 3 ms after the last one
    auto after = std::upper_bound(sent.begin(), sent.end(), last);
    CHECK(after != sent.end());
    if (after != sent.end()) {
        CHECK(*after - last >= iv + 3 * ms - 100'000 && *after - last <= iv + 3 * ms + 100'000);
        for (auto it = after + 1; it != sent.end(); ++it)  // even again
            CHECK(*it - *(it - 1) >= iv - 100'000 && *it - *(it - 1) <= iv + 100'000);
    }
    const uint64_t last2 = sent.back();
    p.shift(-4 * static_cast<int64_t>(ms));
    run(at, t0 + 300 * ms);
    auto after2 = std::upper_bound(sent.begin(), sent.end(), last2);
    CHECK(after2 != sent.end());
    if (after2 != sent.end())
        CHECK(*after2 - last2 >= iv - 4 * ms - 100'000 && *after2 - last2 <= iv - 4 * ms + 100'000);
}

// a source always ahead, the compositor drawing nothing for 40-110 ms now
// and then: the frames after each pause on the grid from before (mutter's
// pauses moved it to wherever the late frame came)
void test_pause_keeps_grid()
{
    const uint64_t iv = kSec / 60;
    FramePacer p(60);
    const uint64_t t0 = 1000 * kSec + 3'000'000;
    std::vector<uint64_t> sent;
    uint64_t t = t0;
    const uint64_t pauses[] = {48'000'000, 107'000'000, 61'000'000};
    for (int round = 0; round < 3; round++) {
        for (const uint64_t end = t + 200'000'000; t < end; t += 100'000)
            if (p.take(t))
                sent.push_back(t);
        t += pauses[round];  // nothing drawn meanwhile
    }
    size_t on_grid = 0, off = 0, close = 0;
    for (size_t i = 1; i < sent.size(); i++) {
        const uint64_t ph = (sent[i] - t0) % iv;
        (ph < 200'000 || iv - ph < 200'000 ? on_grid : off)++;
        close += sent[i] - sent[i - 1] < iv / 2;
    }
    CHECK(off <= 3);  // the late one after each pause
    CHECK_EQ(close, size_t{0});
    CHECK(on_grid >= sent.size() - 4);
}

// half of what is asked, at most a quarter period either way
void test_phase_step()
{
    const uint64_t iv = kSec / 60;
    CHECK_EQ(phase_step(2'000'000, iv), 1'000'000);
    CHECK_EQ(phase_step(-3'000'000, iv), -1'500'000);
    CHECK_EQ(phase_step(20'000'000, iv), static_cast<int64_t>(iv / 4));
    CHECK_EQ(phase_step(-20'000'000, iv), -static_cast<int64_t>(iv / 4));
    CHECK_EQ(phase_step(0, iv), 0);
}

// the message, byte for byte as urdpc writes it
void test_vsync_message()
{
    const auto m = vsync_message(-2500);
    const uint8_t want[8] = {0x01, 0, 0, 0, 0x3c, 0xf6, 0xff, 0xff};
    CHECK(std::equal(m.begin(), m.end(), want));
    CHECK(parse_vsync_message(m.data(), m.size()) == -2500);
    CHECK(!parse_vsync_message(m.data(), 7));
    const uint8_t v2[8] = {2, 0, 0, 0, 0, 0, 0, 0};
    CHECK(!parse_vsync_message(v2, 8));
    CHECK(parse_vsync_message(vsync_message(0).data(), 8) == 0);
}

int main()
{
    test_shift();
    test_pause_keeps_grid();
    test_phase_step();
    test_vsync_message();
    test_basics();
    test_jitter_loses_nothing();
    test_ceiling();
    test_slower_source();
    return test_result();
}
