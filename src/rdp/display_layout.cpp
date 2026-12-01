// SPDX-License-Identifier: GPL-3.0-or-later
#include "rdp/display_layout.h"

#include <algorithm>

namespace urdp {

std::optional<DesktopSize> desktop_size_for(const std::vector<MonitorRequest>& monitors, int max_width)
{
    if (monitors.empty())
        return std::nullopt;
    auto it = std::find_if(monitors.begin(), monitors.end(), [](const MonitorRequest& m) { return m.flags & 1; });
    const MonitorRequest& m = it != monitors.end() ? *it : monitors.front();
    if (m.width < kMinMonitorSize || m.width > kMaxMonitorSize || m.height < kMinMonitorSize ||
        m.height > kMaxMonitorSize)
        return std::nullopt;
    const int w = std::min(static_cast<int>(m.width), max_width) & ~1;
    const int h = static_cast<int>(m.height) & ~1;
    return DesktopSize{w, h};
}

}  // namespace urdp
