// SPDX-License-Identifier: GPL-3.0-or-later
#include "capture/rate_lift.h"

namespace urdp {

void RateLift::on_format(int max_fps, bool size_wanted)
{
    ready_ = !lifted_ && size_wanted && max_fps == monitor_fps_;
}

void RateLift::on_resize()
{
    lifted_ = false;
    ready_ = false;
}

bool RateLift::on_frame()
{
    if (!enabled_ || lifted_ || !ready_ || lifted_fps() == monitor_fps_)
        return false;
    ready_ = false;
    lifted_ = true;
    return true;
}

}  // namespace urdp
