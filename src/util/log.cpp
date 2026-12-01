// SPDX-License-Identifier: GPL-3.0-or-later
#include "util/log.h"

#include <cstdlib>
#include <sys/time.h>

namespace urdp {

void log_prefix(const char* level)
{
    timeval tv{};
    gettimeofday(&tv, nullptr);
    tm t{};
    localtime_r(&tv.tv_sec, &t);
    std::fprintf(stderr, "%02d:%02d:%02d.%03ld [%s] ", t.tm_hour, t.tm_min, t.tm_sec,
                 static_cast<long>(tv.tv_usec / 1000), level);
}

bool trace_latency()
{
    static const bool on = std::getenv("URDP_TRACE_LATENCY") != nullptr;
    return on;
}

}  // namespace urdp
