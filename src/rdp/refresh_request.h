// SPDX-License-Identifier: GPL-3.0-or-later
// The refresh rate a client asks for the session's monitor, at connection
// time: unreal-rdp's client (urdpc) asks for a static virtual channel named
// "urhz" and the rate in Hz ("urhz60", "urhz144"), never used for data;
// standard clients ask for nothing. The monitor then refreshes as the
// client's display does, so animations drawn at the monitor's rate move in
// even steps on the client's screen (144 Hz content on a 60 Hz display is
// shown two or three frames apart, an uneven step).
#pragma once

#include <algorithm>
#include <cstdio>
#include <functional>

namespace urdp {

inline constexpr int kRefreshMaxHz = 999;  // "urhz" and three digits: seven characters

// The rate asked for, given whether the client joined a static channel of
// that name (case-insensitive, as RDP channel names are); the highest if it
// asked for several; 0: none.
inline int requested_refresh(const std::function<bool(const char*)>& joined)
{
    char name[8];
    for (int hz = kRefreshMaxHz; hz >= 1; hz--) {
        std::snprintf(name, sizeof name, "urhz%d", hz);
        if (joined(name))
            return hz;
    }
    return 0;
}

// The monitor's refresh rate: the client's wish, else fallback (--refresh),
// never above the frame rate ceiling (--fps).
inline int monitor_refresh(int requested, int fallback, int max_fps)
{
    return std::clamp(requested > 0 ? requested : fallback, 1, std::max(max_fps, 1));
}

}  // namespace urdp
