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

namespace {

int macroblocks(int w, int h) { return ((w + 15) / 16) * ((h + 15) / 16); }

bool fits(const Band& b, const EncoderCaps& caps)
{
    return (!caps.max_width || b.width <= caps.max_width) && (!caps.max_height || b.height <= caps.max_height) &&
           (!caps.max_macroblocks || macroblocks(b.width, b.height) <= caps.max_macroblocks);
}

std::vector<Band> grid(int width, int height, int cols, int rows)
{
    std::vector<Band> tiles;
    const auto columns = split_bands(width, cols);
    for (const Band& r : split_bands(height, rows))
        for (const Band& c : columns)
            tiles.push_back({r.y, r.height, c.y, c.height});
    return tiles;
}

}  // namespace

std::vector<Band> split_tiles(int width, int height, int bands, const EncoderCaps& caps)
{
    if (width <= 0 || height <= 0)
        return {};
    auto at_least = [](int size, int max) { return max > 0 ? (size + max - 1) / max : 1; };
    // no tile below the encoders' smallest picture: as many rows (columns)
    // as there are 16 pixel steps of at least that size
    auto step = [](int min) { return std::max(16, (min + 15) / 16 * 16); };
    const int max_rows = std::max(1, height / step(caps.min_height));
    const int max_cols = std::max(1, width / step(caps.min_width));
    int rows = std::clamp(std::max(bands, at_least(height, caps.max_height)), 1, max_rows);
    int cols = std::clamp(at_least(width, caps.max_width), 1, max_cols);
    for (;;) {
        auto tiles = grid(width, height, cols, rows);
        const bool ok = std::all_of(tiles.begin(), tiles.end(), [&](const Band& t) { return fits(t, caps); });
        if (ok || (rows >= max_rows && cols >= max_cols))
            return tiles;
        // too wide (the 16 pixel rounding can make a column wider than
        // width / cols): another column; else (too high, too many
        // macroblocks) another band while there can be one
        const bool too_wide = std::any_of(tiles.begin(), tiles.end(),
                                          [&](const Band& t) { return caps.max_width && t.width > caps.max_width; });
        if ((too_wide || rows >= max_rows) && cols < max_cols)
            cols++;
        else
            rows++;
    }
}

}  // namespace urdp
