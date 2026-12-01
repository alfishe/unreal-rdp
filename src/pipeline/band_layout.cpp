// SPDX-License-Identifier: GPL-3.0-or-later
#include "pipeline/band_layout.h"

#include <algorithm>

namespace urdp {

std::vector<Band> split_bands(int height, int count)
{
    constexpr int kAlign = 16;
    std::vector<Band> bands;
    if (height <= 0)
        return bands;
    count = std::clamp(count, 1, std::max(1, height / kAlign));
    int y = 0;
    for (int i = 0; i < count; i++) {
        const int remaining = height - y;
        int h = remaining;
        if (i + 1 < count) {
            h = (remaining / (count - i) + kAlign / 2) / kAlign * kAlign;
            h = std::clamp(h, kAlign, remaining - kAlign * (count - i - 1));
        }
        bands.push_back({y, h});
        y += h;
    }
    return bands;
}

}  // namespace urdp
