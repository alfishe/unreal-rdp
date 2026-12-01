// SPDX-License-Identifier: GPL-3.0-or-later
// The desktop size for a client's monitor layout (display control,
// [MS-RDPEDISP] 2.2.2.2). The desktop is one virtual monitor, so the layout
// comes down to one size: the primary monitor's.
#pragma once

#include <cstdint>
#include <optional>
#include <vector>

namespace urdp {

struct MonitorRequest
{
    uint32_t flags = 0;  // 1: primary
    int32_t left = 0;
    int32_t top = 0;
    uint32_t width = 0;
    uint32_t height = 0;
};

struct DesktopSize
{
    int width = 0;
    int height = 0;
    bool operator==(const DesktopSize&) const = default;
};

// Sizes [MS-RDPEDISP] allows.
constexpr uint32_t kMinMonitorSize = 200;
constexpr uint32_t kMaxMonitorSize = 8192;
// NVENC encodes H.264 at most 4096 pixels wide; height is split into bands.
constexpr int kMaxDesktopWidth = 4096;

// The primary monitor's size (the first monitor's if none is marked
// primary), made even (H.264 4:2:0) and at most max_width wide. Nothing for
// an empty layout or a size outside 200..8192.
std::optional<DesktopSize> desktop_size_for(const std::vector<MonitorRequest>& monitors,
                                            int max_width = kMaxDesktopWidth);

}  // namespace urdp
