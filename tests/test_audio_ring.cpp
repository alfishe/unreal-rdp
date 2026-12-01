// SPDX-License-Identifier: GPL-3.0-or-later
#include <cstdint>
#include <vector>

#include "audio/audio_ring.h"
#include "check.h"

using urdp::AudioRing;

namespace {

constexpr uint64_t kMs = 1'000'000;

// stereo frames whose samples count up from `from`
std::vector<int16_t> frames(int from, int n)
{
    std::vector<int16_t> v;
    for (int i = 0; i < n; i++) {
        v.push_back(static_cast<int16_t>(from + i));
        v.push_back(static_cast<int16_t>(-(from + i)));
    }
    return v;
}

void test_blocks_and_times()
{
    AudioRing r(48000, 2, 48000);
    std::vector<int16_t> out;
    uint64_t t = 0;
    CHECK(!r.pop(480, &out, &t));  // empty
    // two pushes of 256 frames, the second 1 ms late (a cycle's jitter)
    auto a = frames(0, 256), b = frames(256, 256);
    r.push(a.data(), 256, 1000 * kMs);
    CHECK(!r.pop(480, &out, &t) && r.frames() == 256);  // not a whole block yet
    r.push(b.data(), 256, 1000 * kMs + 256 * 1'000'000'000ULL / 48000 + kMs);
    CHECK(r.pop(480, &out, &t));
    CHECK(t == 1000 * kMs && out.size() == 960);
    CHECK(out[0] == 0 && out[1] == 0 && out[958] == 479 && out[959] == -479);
    CHECK(r.frames() == 32);
    // the rest starts inside the second push: its own time, plus 224 frames
    auto c = frames(512, 448);
    r.push(c.data(), 448, 2000 * kMs);
    CHECK(r.pop(480, &out, &t));
    CHECK(out[0] == 480);
    const uint64_t second = 1000 * kMs + 256 * 1'000'000'000ULL / 48000 + kMs;
    CHECK(t == second + 224 * 1'000'000'000ULL / 48000);
    CHECK(!r.pop(0, &out, &t));
    CHECK(r.dropped_frames() == 0);
}

void test_overflow_drops_oldest()
{
    AudioRing r(48000, 2, 1000);
    auto a = frames(0, 800);
    r.push(a.data(), 800, 0);
    auto b = frames(800, 600);
    r.push(b.data(), 600, 100 * kMs);
    CHECK(r.frames() == 1000 && r.dropped_frames() == 400);
    std::vector<int16_t> out;
    uint64_t t = 0;
    CHECK(r.pop(100, &out, &t));
    CHECK(out[0] == 400);                                      // the newest are kept
    CHECK(t == 400 * 1'000'000'000ULL / 48000);                // time of frame 400 of the first push
    CHECK(r.pop(400, &out, &t) && out[0] == 500);
    CHECK(r.pop(100, &out, &t) && out[0] == 900 && t == 100 * kMs + 100 * 1'000'000'000ULL / 48000);
    // one push larger than the whole ring
    auto big = frames(0, 2500);
    r.push(big.data(), 2500, 5000 * kMs);
    CHECK(r.frames() == 1000);
    CHECK(r.pop(1000, &out, &t) && out[0] == 1500 && t == 5000 * kMs + 1500 * 1'000'000'000ULL / 48000);
}

void test_clear()
{
    AudioRing r(48000, 2, 1000);
    auto a = frames(0, 300);
    r.push(a.data(), 300, 7 * kMs);
    r.clear();
    CHECK(r.frames() == 0);
    std::vector<int16_t> out;
    uint64_t t = 0;
    CHECK(!r.pop(1, &out, &t));
    r.push(a.data(), 0, 1);  // nothing
    CHECK(r.frames() == 0);
    r.push(a.data(), 300, 9 * kMs);
    CHECK(r.pop(300, &out, &t) && t == 9 * kMs && out[0] == 0);
}

}  // namespace

int main()
{
    test_blocks_and_times();
    test_overflow_drops_oldest();
    test_clear();
    return test_result();
}
