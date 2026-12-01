// SPDX-License-Identifier: GPL-3.0-or-later
#include "pipeline/frame_pacer.h"

#include <algorithm>

namespace urdp {

void FramePacer::set_fps(int fps)
{
    interval_ns_ = 1'000'000'000ULL / static_cast<uint64_t>(std::max(fps, 1));
    // a frame late by up to half a period lets the next one go that much
    // sooner, so late and early frames even out
    cap_ns_ = interval_ns_ + interval_ns_ / 2;
    started_ = false;
}

uint64_t FramePacer::credit_at(uint64_t now_ns) const
{
    if (!started_)
        return interval_ns_;  // one frame at once, the next a period later
    const uint64_t earned = now_ns > last_ns_ ? now_ns - last_ns_ : 0;
    return std::min(cap_ns_, credit_ns_ + earned);
}

bool FramePacer::take(uint64_t now_ns)
{
    const uint64_t credit = credit_at(now_ns);
    if (credit < interval_ns_)
        return false;
    if (started_ && now_ns > last_ns_ && credit_ns_ + (now_ns - last_ns_) > cap_ns_) {
        // after a pause (the compositor drew nothing for a while): this one
        // at once, the next on the grid from before, not a period from now
        // (a grid at a new place each time, the client's refreshes would
        // have it on their hand-overs until it moves it back, seconds)
        const uint64_t was_due = last_ns_ + (interval_ns_ - credit_ns_);
        uint64_t next = was_due + (now_ns - was_due + interval_ns_ - 1) / interval_ns_ * interval_ns_;
        if (next - now_ns < interval_ns_ / 2)
            next += interval_ns_;  // not two in a row
        // no credit, earning from a period before `next` (later than now
        // when next is more than a period on)
        credit_ns_ = 0;
        last_ns_ = next - interval_ns_;
        return true;
    }
    credit_ns_ = credit - interval_ns_;
    last_ns_ = now_ns;
    started_ = true;
    return true;
}

int64_t phase_step(int64_t shift_ns, uint64_t interval_ns)
{
    const int64_t most = static_cast<int64_t>(interval_ns / 4);
    return std::clamp<int64_t>(shift_ns / 2, -most, most);
}

void FramePacer::shift(int64_t ns)
{
    // before the first frame take() sets last_ns_ anyway
    if (ns >= 0)
        last_ns_ += static_cast<uint64_t>(ns);
    else
        last_ns_ -= std::min(last_ns_, static_cast<uint64_t>(-ns));
}

uint64_t FramePacer::due_ns(uint64_t now_ns) const
{
    if (started_ && now_ns < last_ns_)
        return last_ns_ + (interval_ns_ - std::min(credit_ns_, interval_ns_));  // earning starts later (a pause)
    const uint64_t credit = credit_at(now_ns);
    return credit >= interval_ns_ ? now_ns : now_ns + (interval_ns_ - credit);
}

}  // namespace urdp
