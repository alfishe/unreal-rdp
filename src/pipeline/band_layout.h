// SPDX-License-Identifier: GPL-3.0-or-later
// Splits the desktop into horizontal bands, and bands wider than an encoder
// takes into tiles side by side. Each tile is a separate GFX surface with
// its own H.264 stream and encoder session, so tiles encode in parallel on
// GPUs with more than one encoder engine.
#pragma once

#include <cstdint>
#include <vector>

#include "encode/encoder.h"

namespace urdp {

// A tile of the desktop (a whole band unless the band is split)
struct Band
{
    int y = 0;
    int height = 0;
    int x = 0;
    int width = 0;  // 0 (split_bands): the desktop's width
};

// Every band except the last starts and ends on a 16 pixel row (one H.264
// macroblock), the last band takes the remainder. Fewer bands are returned
// when the height is too small for the requested count.
std::vector<Band> split_bands(int height, int count);

// At least `bands` bands of a width x height desktop, as many bands and
// columns as it takes for every tile to be within caps (the encoders'
// limits: encoder_caps()); split with split_bands() along both sides.
// Row by row, left to right. More rows come first where a picture has too
// many macroblocks (a band keeps the desktop's width while it can). No tile
// is smaller than the caps' smallest picture where the desktop is not:
// fewer bands than asked then. Empty for an empty desktop; tiles over caps
// only where 16 pixel tiles would not do (logged by the caller as the
// encoders fail).
std::vector<Band> split_tiles(int width, int height, int bands, const EncoderCaps& caps);

// Bands when none are asked for: one per encoder engine (more sessions on
// one engine only share it, and take sessions a GPU has few of), 2 where the
// count is not known (software encoders: two threads' worth of work).
inline int default_bands(const EncoderCaps& caps)
{
    return caps.engines > 0 ? caps.engines : 2;
}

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
