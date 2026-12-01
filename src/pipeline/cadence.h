// SPDX-License-Identifier: GPL-3.0-or-later
// How even a stream of frames is: their intervals, and how many of them
// are far from the usual one. A smooth animation needs frames at an even
// pace, not only enough of them: at 60 fps, one interval of 33 ms (a frame
// missing) or two frames 1 ms apart (one shown for no refresh) are the
// jerks the eye sees, while the frame rate stays 60.
//
// One thread.
#pragma once

#include <algorithm>
#include <cstdint>
#include <vector>

namespace urdp {

class Cadence
{
public:
    struct Summary
    {
        size_t intervals = 0;
        uint64_t min_ns = 0;
        uint64_t p50_ns = 0;
        uint64_t max_ns = 0;
        size_t gaps = 0;     // longer than 1.5 times the usual one (a frame missing)
        size_t bunched = 0;  // shorter than half the usual one (two close together)
    };

    // A frame at t_ns (a clock that only goes on; a time not after the last
    // one starts anew, as after a pause of the stream).
    void add(uint64_t t_ns)
    {
        if (last_ns_ && t_ns > last_ns_)
            intervals_.push_back(t_ns - last_ns_);
        last_ns_ = t_ns;
    }
    // The pause before the next frame is no interval (output was off, the
    // picture stood still): the next one starts anew.
    void restart() { last_ns_ = 0; }

    // The intervals since the last take(); intervals of idle (longer than
    // idle_ns, the picture standing) are left out.
    Summary take(uint64_t idle_ns)
    {
        Summary s;
        std::vector<uint64_t> v;
        v.reserve(intervals_.size());
        for (uint64_t i : intervals_)
            if (i <= idle_ns)
                v.push_back(i);
        intervals_.clear();
        if (v.empty())
            return s;
        s.intervals = v.size();
        s.min_ns = *std::min_element(v.begin(), v.end());
        s.max_ns = *std::max_element(v.begin(), v.end());
        std::vector<uint64_t> sorted = v;
        std::nth_element(sorted.begin(), sorted.begin() + static_cast<long>(sorted.size() / 2), sorted.end());
        s.p50_ns = sorted[sorted.size() / 2];
        for (uint64_t i : v) {
            s.gaps += i * 2 > s.p50_ns * 3;
            s.bunched += i * 2 < s.p50_ns;
        }
        return s;
    }

private:
    uint64_t last_ns_ = 0;
    std::vector<uint64_t> intervals_;
};

// Whether the frame rate asked is kept, per statistics period. Short: fewer
// frames sent than the rate asked (below 90 %) while frames waited because
// the pipe (encoders, network, client) was full. Fewer frames because the
// source drew fewer (a 60 fps video on a 144 Hz monitor) are no shortfall:
// nothing waited. Says it on the first short period, again every
// `repeat` periods while short, and once when the rate is kept again.
class RateWatch
{
public:
    enum class Say { Nothing, Short, Kept };

    explicit RateWatch(int repeat = 6) : repeat_(repeat) {}

    Say take(double secs, size_t sent, size_t waited, uint64_t interval_ns)
    {
        const double asked = interval_ns ? secs * 1e9 / static_cast<double>(interval_ns) : 0;
        const bool now_short = waited > 0 && static_cast<double>(sent) < 0.9 * asked;
        if (!now_short) {
            const bool was = short_periods_ > 0;
            short_periods_ = 0;
            return was ? Say::Kept : Say::Nothing;
        }
        return short_periods_++ % repeat_ == 0 ? Say::Short : Say::Nothing;
    }

private:
    int repeat_;
    int short_periods_ = 0;
};

}  // namespace urdp
