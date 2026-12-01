// SPDX-License-Identifier: GPL-3.0-or-later
// Splits the desktop into horizontal bands. Each band is a separate GFX
// surface with its own H.264 stream and encoder session, so bands encode in
// parallel on GPUs with more than one encoder engine.
#pragma once

#include <cstdint>
#include <vector>

namespace urdp {

struct Band
{
    int y = 0;
    int height = 0;
};

// Every band except the last starts and ends on a 16 pixel row (one H.264
// macroblock), the last band takes the remainder. Fewer bands are returned
// when the height is too small for the requested count.
std::vector<Band> split_bands(int height, int count);

// A band's share of a bitrate cap for the whole picture: by its rows. 0
// stays 0 (no cap).
inline uint32_t band_bitrate(uint32_t max_bitrate, int band_rows, int total_rows)
{
    if (!max_bitrate || band_rows <= 0 || total_rows <= 0)
        return max_bitrate;
    return static_cast<uint32_t>(static_cast<uint64_t>(max_bitrate) * static_cast<uint64_t>(band_rows) /
                                 static_cast<uint64_t>(total_rows));
}

}  // namespace urdp
