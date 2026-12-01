// SPDX-License-Identifier: GPL-3.0-or-later
#include "pipeline/avc444_motion.h"

namespace urdp {

bool Avc444Motion::full_colour(uint64_t now_ns, size_t last_main_bytes)
{
    const bool little = last_main_bytes != kUnknown && last_main_bytes < cfg_.still_bytes;
    if (!little)
        little_run_ = false;
    else if (!little_run_)
        little_run_ = true, little_since_ns_ = now_ns;
    // a clock that went back: a huge gap (unsigned), not motion
    const bool soon = started_ && now_ns - last_ns_ < cfg_.motion_gap_ns;
    if (!soon)
        moving_ = false;  // a frame alone
    else if (!little)
        moving_ = true;
    else if (moving_ && now_ns - little_since_ns_ >= cfg_.settle_ns)
        moving_ = false;  // in motion, but changing little for a while now
    started_ = true;
    last_ns_ = now_ns;
    pending_ = cfg_.adaptive && moving_;
    return !pending_;
}

}  // namespace urdp
