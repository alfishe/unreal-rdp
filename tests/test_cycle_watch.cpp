// SPDX-License-Identifier: GPL-3.0-or-later
#include <string>

#include "audio/cycle_watch.h"
#include "check.h"

using urdp::CycleWatch;

namespace {

// n cycles of `frames`; how many messages, the last one in *last
int feed(CycleWatch& w, uint32_t frames, int n, std::string* last = nullptr)
{
    int msgs = 0;
    for (int i = 0; i < n; i++)
        if (auto m = w.cycle(frames)) {
            msgs++;
            if (last)
                *last = *m;
        }
    return msgs;
}

void test_asked_length_is_quiet()
{
    CycleWatch w(256, 48000, 10);
    CHECK_EQ(feed(w, 256, 1000), 0);
    CHECK_EQ(feed(w, 128, 1000), 0);  // shorter than asked: fine
    CHECK_EQ(feed(w, 0, 100), 0);
}

void test_forced_quantum_told_once_and_back()
{
    CycleWatch w(256, 48000, 10);
    feed(w, 256, 100);
    std::string m;
    CHECK_EQ(feed(w, 2048, 9, &m), 0);  // not settled yet
    CHECK(!w.too_long());
    CHECK_EQ(feed(w, 2048, 1000, &m), 1);
    CHECK(w.too_long());
    CHECK(m.find("2048 frames (42.7 ms), 256 asked for") != std::string::npos);
    CHECK(m.find("clock.force-quantum 0") != std::string::npos);
    CHECK_EQ(feed(w, 1024, 100, &m), 1);  // another long length: told again
    CHECK(m.find("1024 frames (21.3 ms)") != std::string::npos);
    CHECK_EQ(feed(w, 256, 100, &m), 1);
    CHECK(m.find("back to 256 frames (5.3 ms)") != std::string::npos);
    CHECK(!w.too_long());
    CHECK_EQ(feed(w, 256, 100), 0);
}

void test_single_odd_cycles_ignored()
{
    CycleWatch w(256, 48000, 10);
    feed(w, 256, 50);
    for (int i = 0; i < 100; i++) {
        CHECK(!w.cycle(4096));  // now and then one long cycle
        CHECK_EQ(feed(w, 256, 5), 0);
    }
    // the first steady length, when short, is not told either
    CycleWatch fresh(256, 48000, 10);
    CHECK_EQ(feed(fresh, 128, 100), 0);
    CHECK_EQ(feed(fresh, 256, 100), 0);
}

}  // namespace

int main()
{
    test_asked_length_is_quiet();
    test_forced_quantum_told_once_and_back();
    test_single_odd_cycles_ignored();
    return test_result();
}
