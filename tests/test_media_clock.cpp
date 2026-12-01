// SPDX-License-Identifier: GPL-3.0-or-later
#include <cstdlib>
#include <initializer_list>
#include <ctime>

#include "audio/media_clock.h"
#include "check.h"

using namespace urdp;

namespace {

void test_pack()
{
    // 13:45:07.123
    const uint32_t d = ((13 * 60 + 45) * 60 + 7) * 1000 + 123;
    const uint32_t p = pack_gfx_timestamp(d);
    CHECK(p == ((13u << 22) | (45u << 16) | (7u << 10) | 123u));
    CHECK(unpack_gfx_timestamp(p) == d);
    for (uint32_t v : {0u, 999u, 1000u, 59'999u, 3'599'999u, kMsPerDay - 1})
        CHECK(unpack_gfx_timestamp(pack_gfx_timestamp(v)) == v);
    CHECK(unpack_gfx_timestamp(pack_gfx_timestamp(kMsPerDay + 5)) == 5);  // wraps
}

void test_diff()
{
    CHECK(day_ms_diff(1000, 1500) == 500);
    CHECK(day_ms_diff(1500, 1000) == -500);
    CHECK(day_ms_diff(kMsPerDay - 100, 50) == 150);  // across midnight
    CHECK(day_ms_diff(50, kMsPerDay - 100) == -150);
}

void test_now()
{
    // the monotonic clock maps onto the time of day; a later instant is
    // later by as much
    const uint64_t now = monotonic_now_ns();
    timespec rt{};
    clock_gettime(CLOCK_REALTIME, &rt);
    tm t{};
    localtime_r(&rt.tv_sec, &t);
    const uint32_t wall = ((static_cast<uint32_t>(t.tm_hour) * 60 + static_cast<uint32_t>(t.tm_min)) * 60 +
                           static_cast<uint32_t>(t.tm_sec)) * 1000 + static_cast<uint32_t>(rt.tv_nsec / 1'000'000);
    CHECK(std::abs(day_ms_diff(wall, ms_of_day(now))) <= 5);
    CHECK(day_ms_diff(ms_of_day(now), ms_of_day(now + 250'000'000ULL)) == 250);
    CHECK(day_ms_diff(ms_of_day(now), ms_of_day(now - 40'000'000ULL)) == -40);
}

}  // namespace

int main()
{
    test_pack();
    test_diff();
    test_now();
    return test_result();
}
