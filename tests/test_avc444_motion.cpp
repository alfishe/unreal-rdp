// SPDX-License-Identifier: GPL-3.0-or-later
#include "pipeline/avc444_motion.h"

#include <vector>

#include "check.h"

using namespace urdp;

namespace {

constexpr uint64_t kMs = 1'000'000ULL;
constexpr uint64_t kT0 = 1'000'000 * kMs;  // a monotonic clock far from 0

struct Sim
{
    int full = 0;     // frames with both views (LC 0)
    int plain = 0;    // frames without the colour detail (AVC420)
    int refines = 0;  // colour detail sent after (LC 2)
    bool ends_full = false;  // the picture left standing has its colour detail
};

// Frames at the given times, as the pipeline runs it: a refine timer set
// for refine_due_ns() fires unless a frame comes first; the run ends `tail`
// after the last frame.
Sim simulate(Avc444Motion& m, const std::vector<uint64_t>& at, uint64_t tail = 1000 * kMs)
{
    Sim s;
    bool last_full = false;
    auto fire_until = [&](uint64_t t) {
        const uint64_t due = m.refine_due_ns();
        if (due && due <= t) {
            s.refines++;
            m.refined();
            last_full = true;
            CHECK_EQ(m.refine_due_ns(), 0u);
        }
    };
    for (uint64_t t : at) {
        fire_until(t);
        if (m.full_colour(t)) {
            s.full++;
            last_full = true;
            CHECK_EQ(m.refine_due_ns(), 0u);
        } else {
            s.plain++;
            last_full = false;
            CHECK(m.refine_due_ns() > t);
        }
    }
    if (!at.empty())
        fire_until(at.back() + tail);
    s.ends_full = last_full;
    return s;
}

std::vector<uint64_t> every(uint64_t from, uint64_t step, int n)
{
    std::vector<uint64_t> v;
    for (int i = 0; i < n; i++)
        v.push_back(from + step * static_cast<uint64_t>(i));
    return v;
}

// a frame alone goes in full colour, nothing follows it
void test_single_frame()
{
    Avc444Motion m;
    CHECK(m.full_colour(kT0));
    CHECK_EQ(m.refine_due_ns(), 0u);
}

// a stream: its first frame comes alone (full colour), the rest without
// the detail, which comes once after the last one, settle later
void test_stream()
{
    Avc444Motion m;
    CHECK(m.full_colour(kT0));
    CHECK(!m.full_colour(kT0 + 7 * kMs));
    CHECK_EQ(m.refine_due_ns(), kT0 + 7 * kMs + 50 * kMs);
    CHECK(!m.full_colour(kT0 + 14 * kMs));
    CHECK_EQ(m.refine_due_ns(), kT0 + 14 * kMs + 50 * kMs);  // moves with each frame
    m.refined();
    CHECK_EQ(m.refine_due_ns(), 0u);

    Avc444Motion m2;
    const Sim s = simulate(m2, every(kT0, 6'944'444, 144));  // 1 s at 144 fps
    CHECK_EQ(s.full, 1);
    CHECK_EQ(s.plain, 143);
    CHECK_EQ(s.refines, 1);
    CHECK(s.ends_full);
}

// video at 24 fps and 60 fps is motion; typing (8 keys a second) is not
void test_rates()
{
    for (uint64_t step : {41'666'667ULL, 16'666'667ULL}) {
        Avc444Motion m;
        const Sim s = simulate(m, every(kT0, step, 48));
        CHECK_EQ(s.full, 1);
        CHECK_EQ(s.plain, 47);
        CHECK_EQ(s.refines, 1);
        CHECK(s.ends_full);
    }
    Avc444Motion m;
    const Sim s = simulate(m, every(kT0, 125 * kMs, 20));
    CHECK_EQ(s.full, 20);
    CHECK_EQ(s.plain, 0);
    CHECK_EQ(s.refines, 0);
    CHECK(s.ends_full);
}

// bursts (scrolling, a pause, scrolling again): each burst ends in full
// colour; a refine is never sent while frames keep coming
void test_bursts()
{
    std::vector<uint64_t> at = every(kT0, 8 * kMs, 30);
    const auto b2 = every(kT0 + 2000 * kMs, 8 * kMs, 30);
    at.insert(at.end(), b2.begin(), b2.end());
    Avc444Motion m;
    const Sim s = simulate(m, at);
    CHECK_EQ(s.full, 2);
    CHECK_EQ(s.plain, 58);
    CHECK_EQ(s.refines, 2);
    CHECK(s.ends_full);
}

// the gap is "less than": a frame exactly motion_gap after the last one
// comes alone; just under it is motion
void test_gap_edge()
{
    Avc444Motion m;
    CHECK(m.full_colour(kT0));
    CHECK(m.full_colour(kT0 + 50 * kMs));
    CHECK(!m.full_colour(kT0 + 100 * kMs - 1));
}

// the settings: other gap and settle
void test_config()
{
    Avc444Motion::Config c;
    c.motion_gap_ns = 20 * kMs;
    c.settle_ns = 100 * kMs;
    Avc444Motion m(c);
    CHECK(m.full_colour(kT0));
    CHECK(m.full_colour(kT0 + 30 * kMs));  // 30 ms: not motion with a 20 ms gap
    CHECK(!m.full_colour(kT0 + 40 * kMs));
    CHECK_EQ(m.refine_due_ns(), kT0 + 140 * kMs);
}

// adaptive off: every frame in full colour, nothing ever due
void test_off()
{
    Avc444Motion::Config c;
    c.adaptive = false;
    Avc444Motion m(c);
    const Sim s = simulate(m, every(kT0, 7 * kMs, 100));
    CHECK_EQ(s.full, 100);
    CHECK_EQ(s.plain, 0);
    CHECK_EQ(s.refines, 0);
}

// reset (new client, new size): the next frame comes alone, nothing due
void test_reset()
{
    Avc444Motion m;
    CHECK(m.full_colour(kT0));
    CHECK(!m.full_colour(kT0 + 5 * kMs));
    m.reset();
    CHECK_EQ(m.refine_due_ns(), 0u);
    CHECK(m.full_colour(kT0 + 10 * kMs));
}

// frames that come fast but change little (a player redrawing a still
// picture): in full colour; once they change a lot: without the detail
void test_redraws()
{
    Avc444Motion m;  // still_bytes 1024
    CHECK(m.full_colour(kT0, 500));
    for (int i = 1; i <= 30; i++)
        CHECK(m.full_colour(kT0 + static_cast<uint64_t>(i) * 30 * kMs, 300));
    CHECK_EQ(m.refine_due_ns(), 0u);
    // motion starts: the frame after the first big one goes without
    CHECK(!m.full_colour(kT0 + 31 * 30 * kMs, 40000));
    CHECK(m.refine_due_ns() != 0);
    CHECK(!m.full_colour(kT0 + 32 * 30 * kMs, 40000));
    // motion ends while frames keep coming: once they have changed little
    // for settle (50 ms), the next one carries the detail (nothing due
    // after it)
    CHECK(!m.full_colour(kT0 + 33 * 30 * kMs, 200));
    CHECK(!m.full_colour(kT0 + 34 * 30 * kMs, 200));
    CHECK(m.full_colour(kT0 + 35 * 30 * kMs, 200));  // 60 ms of little change
    CHECK_EQ(m.refine_due_ns(), 0u);
    CHECK(m.full_colour(kT0 + 36 * 30 * kMs, 200));
}

// in motion, changes that hover around still_bytes (some frames a little
// over, some under) at 60 fps: every frame without the detail, no switching
// back and forth (that flickers), the detail once after the last one
void test_hover()
{
    Avc444Motion m;  // still_bytes 1024
    int full = 0, plain = 0, switches = 0;
    bool last = true;
    CHECK(m.full_colour(kT0, Avc444Motion::kUnknown));
    for (int i = 1; i < 120; i++) {
        // two of three frames under the threshold, as in a real session
        const size_t bytes = i % 3 == 0 ? 1300 : 900;
        const bool f = m.full_colour(kT0 + static_cast<uint64_t>(i) * 16'666'667ULL, i == 1 ? 5000 : bytes);
        (f ? full : plain)++;
        switches += f != last;
        last = f;
    }
    CHECK_EQ(full, 0);
    CHECK_EQ(plain, 119);
    CHECK_EQ(switches, 1);
    CHECK(m.refine_due_ns() != 0);
    // a big change ends a run of little ones: settle counts again from the
    // next little one
    Avc444Motion n;
    CHECK(n.full_colour(kT0));
    CHECK(!n.full_colour(kT0 + 10 * kMs, 5000));
    CHECK(!n.full_colour(kT0 + 20 * kMs, 100));  // little since 20
    CHECK(!n.full_colour(kT0 + 60 * kMs, 5000));
    CHECK(!n.full_colour(kT0 + 70 * kMs, 100));  // little since 70
    CHECK(!n.full_colour(kT0 + 110 * kMs, 100));  // 40 ms
    CHECK(n.full_colour(kT0 + 120 * kMs, 100));   // 50 ms
    // reset: out of motion
    CHECK(!n.full_colour(kT0 + 130 * kMs, 5000));
    n.reset();
    CHECK(n.full_colour(kT0 + 140 * kMs, 100));
    CHECK(n.full_colour(kT0 + 150 * kMs, 100));
}

// the size is "less than"; unknown (no frame yet, an IDR): the time rule
void test_change_edge()
{
    Avc444Motion::Config c;
    c.still_bytes = 1000;
    Avc444Motion m(c);
    CHECK(m.full_colour(kT0));
    CHECK(m.full_colour(kT0 + 1 * kMs, 999));
    CHECK(!m.full_colour(kT0 + 2 * kMs, 1000));
    CHECK(!m.full_colour(kT0 + 3 * kMs, Avc444Motion::kUnknown));
    CHECK(!m.full_colour(kT0 + 4 * kMs));
    // adaptive off: a big change changes nothing
    c.adaptive = false;
    Avc444Motion off(c);
    CHECK(off.full_colour(kT0, 50000));
    CHECK(off.full_colour(kT0 + 1 * kMs, 50000));
}

// a clock that goes back (another clock after a restart): not motion
void test_clock_back()
{
    Avc444Motion m;
    CHECK(m.full_colour(kT0));
    CHECK(m.full_colour(kT0 - 5 * kMs));
}

}  // namespace

int main()
{
    test_single_frame();
    test_stream();
    test_rates();
    test_bursts();
    test_gap_edge();
    test_config();
    test_off();
    test_reset();
    test_clock_back();
    test_redraws();
    test_hover();
    test_change_edge();
    return test_result();
}
