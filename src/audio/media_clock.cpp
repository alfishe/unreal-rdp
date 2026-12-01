// SPDX-License-Identifier: GPL-3.0-or-later
#include "audio/media_clock.h"

#include <ctime>

namespace urdp {

uint64_t monotonic_now_ns()
{
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1'000'000'000ULL + static_cast<uint64_t>(ts.tv_nsec);
}

uint32_t ms_of_day(uint64_t monotonic_ns)
{
    timespec rt{}, mt{};
    clock_gettime(CLOCK_REALTIME, &rt);
    clock_gettime(CLOCK_MONOTONIC, &mt);
    const int64_t mono_now = static_cast<int64_t>(mt.tv_sec) * 1'000'000'000LL + mt.tv_nsec;
    const int64_t real_now = static_cast<int64_t>(rt.tv_sec) * 1'000'000'000LL + rt.tv_nsec;
    const int64_t real = real_now - (mono_now - static_cast<int64_t>(monotonic_ns));
    const time_t sec = static_cast<time_t>(real / 1'000'000'000LL);
    tm t{};
    localtime_r(&sec, &t);
    const auto ms = static_cast<uint32_t>((real % 1'000'000'000LL) / 1'000'000LL);
    return ((static_cast<uint32_t>(t.tm_hour) * 60 + static_cast<uint32_t>(t.tm_min)) * 60 +
            static_cast<uint32_t>(t.tm_sec)) * 1000 + ms;
}

uint32_t pack_gfx_timestamp(uint32_t d)
{
    d %= kMsPerDay;
    const uint32_t ms = d % 1000, s = d / 1000 % 60, m = d / 60000 % 60, h = d / 3'600'000;
    return (h << 22) | (m << 16) | (s << 10) | ms;
}

uint32_t unpack_gfx_timestamp(uint32_t ts)
{
    const uint32_t h = ts >> 22, m = (ts >> 16) & 0x3F, s = (ts >> 10) & 0x3F, ms = ts & 0x3FF;
    return ((h * 60 + m) * 60 + s) * 1000 + ms;
}

int32_t day_ms_diff(uint32_t a, uint32_t b)
{
    int64_t d = (static_cast<int64_t>(b) - static_cast<int64_t>(a)) % kMsPerDay;
    if (d > kMsPerDay / 2)
        d -= kMsPerDay;
    else if (d < -static_cast<int64_t>(kMsPerDay / 2))
        d += kMsPerDay;
    return static_cast<int32_t>(d);
}

}  // namespace urdp
