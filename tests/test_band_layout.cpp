// SPDX-License-Identifier: GPL-3.0-or-later
#include "check.h"
#include "pipeline/band_layout.h"

#include <algorithm>
#include <utility>
#include <vector>

using urdp::band_bitrate;
using urdp::Band;
using urdp::EncoderCaps;
using urdp::split_bands;
using urdp::split_tiles;

static EncoderCaps caps(int w, int h, int mbs, int min_w = 0, int min_h = 0, int engines = 0)
{
    EncoderCaps c;
    c.engines = engines;
    c.available = true;
    c.max_width = w;
    c.max_height = h;
    c.max_macroblocks = mbs;
    c.min_width = min_w;
    c.min_height = min_h;
    return c;
}

// NVENC H.264 since Turing (an RTX 5060 Ti's: one engine)
static const EncoderCaps kNvenc = caps(4096, 4096, 65536, 145, 49, 1);

// the tiles cover the desktop once, each within the caps (none below the
// smallest where the desktop is not), in rows of tiles of one height left
// to right, at least `bands` rows where there is room
static void check_tiles(int width, int height, int bands, const EncoderCaps& c)
{
    const auto tiles = split_tiles(width, height, bands, c);
    CHECK(!tiles.empty());
    std::vector<int> cover(static_cast<size_t>(width) * height / 256 + 1, 0);
    long long area = 0;
    int rows = 0, last_y = -1;
    for (const Band& t : tiles) {
        CHECK(t.width > 0 && t.height > 0 && t.x >= 0 && t.y >= 0);
        CHECK(t.x + t.width <= width && t.y + t.height <= height);
        if (c.max_width)
            CHECK(t.width <= c.max_width);
        if (c.max_height)
            CHECK(t.height <= c.max_height);
        if (c.max_macroblocks)
            CHECK(((t.width + 15) / 16) * ((t.height + 15) / 16) <= c.max_macroblocks);
        if (width >= c.min_width)
            CHECK(t.width >= c.min_width);
        if (height >= c.min_height)
            CHECK(t.height >= c.min_height);
        if (t.y != last_y)
            rows++, last_y = t.y;
        area += static_cast<long long>(t.width) * t.height;
    }
    CHECK_EQ(area, static_cast<long long>(width) * height);
    // no overlap: pairwise
    for (size_t i = 0; i < tiles.size(); i++)
        for (size_t j = i + 1; j < tiles.size(); j++) {
            const Band &a = tiles[i], &b = tiles[j];
            CHECK(a.x + a.width <= b.x || b.x + b.width <= a.x || a.y + a.height <= b.y || b.y + b.height <= a.y);
        }
    const int step = std::max(16, (c.min_height + 15) / 16 * 16);
    CHECK(rows >= std::min(bands, std::max(1, height / step)));
}

static void check_covers(int height, int count)
{
    const auto bands = split_bands(height, count);
    CHECK(!bands.empty());
    int y = 0;
    for (size_t i = 0; i < bands.size(); i++) {
        CHECK_EQ(bands[i].y, y);
        CHECK(bands[i].height > 0);
        if (i + 1 < bands.size())
            CHECK_EQ(bands[i].height % 16, 0);
        y += bands[i].height;
    }
    CHECK_EQ(y, height);
}

int main()
{
    // 4K in two bands: macroblock aligned split near the middle
    auto b = split_bands(2160, 2);
    CHECK_EQ(b.size(), 2u);
    CHECK_EQ(b[0].height, 1088);
    CHECK_EQ(b[1].y, 1088);
    CHECK_EQ(b[1].height, 1072);

    // one band is the whole frame
    b = split_bands(1117, 1);
    CHECK_EQ(b.size(), 1u);
    CHECK_EQ(b[0].height, 1117);

    // too small for the requested count: fewer bands, still covering
    b = split_bands(40, 8);
    CHECK_EQ(b.size(), 2u);
    CHECK(split_bands(0, 2).empty());
    CHECK_EQ(split_bands(10, 4).size(), 1u);

    for (int h : {16, 17, 31, 32, 600, 768, 1080, 1117, 1440, 2160, 2880, 4320})
        for (int n = 1; n <= 6; n++)
            check_covers(h, n);

    // tiles: no limits, or limits the desktop is within: the bands as before
    auto t = split_tiles(3840, 2160, 2, EncoderCaps{});
    CHECK_EQ(t.size(), 2u);
    CHECK(t[0].x == 0 && t[0].width == 3840 && t[0].height == 1088 && t[1].y == 1088 && t[1].width == 3840);
    t = split_tiles(3840, 2160, 2, caps(4096, 4096, 0));
    CHECK_EQ(t.size(), 2u);
    // a desktop wider than NVENC takes (Maxwell: 4096): two columns a band
    t = split_tiles(7680, 2160, 2, caps(4096, 4096, 0));
    CHECK_EQ(t.size(), 4u);
    CHECK(t[0].x == 0 && t[0].width == 3840 && t[1].x == 3840 && t[1].width == 3840 && t[1].y == 0);
    CHECK(t[2].y == 1088 && t[2].x == 0 && t[3].x == 3840 && t[3].height == 1072);
    // too many macroblocks (OpenH264: 36864): more bands, full width
    t = split_tiles(7680, 4320, 1, caps(0, 0, 36864));
    CHECK_EQ(t.size(), 4u);
    for (const Band& b : t)
        CHECK_EQ(b.width, 7680);
    // too high: more bands than asked
    t = split_tiles(1920, 5000, 1, caps(4096, 4096, 0));
    CHECK_EQ(t.size(), 2u);
    // x264's 16384
    CHECK_EQ(split_tiles(16400, 64, 1, caps(16384, 16384, 0)).size(), 2u);
    CHECK(split_tiles(0, 100, 2, EncoderCaps{}).empty());
    // the smallest picture: many bands asked, as many as stay 49 rows high
    // (16 of 64 in 1080); a small desktop, fewer bands; a narrow one, whole
    t = split_tiles(1920, 1080, 32, kNvenc);
    CHECK_EQ(t.size(), 16u);
    for (const Band& b : t)
        CHECK(b.height >= 49);
    CHECK_EQ(split_tiles(200, 200, 8, kNvenc).size(), 3u);
    CHECK_EQ(split_tiles(100, 40, 2, kNvenc).size(), 1u);  // smaller than any tile may be: one
    // the smallest and the largest at odds (4 macroblocks a picture, 145
    // wide): the smallest holds, tiles over the largest (the encoder fails)
    t = split_tiles(400, 64, 1, caps(0, 0, 4, 145, 49));
    CHECK_EQ(t.size(), 2u);
    for (const Band& b : t)
        CHECK(b.width >= 145 && b.height >= 49);
    // both ways: the larger smallest, the smaller largest
    for (const auto& [a, b] : {std::pair{caps(16384, 16384, 0), kNvenc}, std::pair{kNvenc, caps(16384, 16384, 0)}}) {
        const EncoderCaps w = urdp::caps_within(a, b);
        CHECK(w.available && w.max_width == 4096 && w.max_height == 4096 && w.max_macroblocks == 65536);
        CHECK(w.min_width == 145 && w.min_height == 49);
        CHECK_EQ(w.engines, 1);  // software knows no count: NVENC's
    }
    CHECK_EQ(urdp::caps_within(caps(0, 0, 0, 0, 0, 3), caps(0, 0, 0, 0, 0, 2)).engines, 2);
    CHECK_EQ(urdp::caps_within(caps(0, 0, 0, 0, 0, 2), caps(0, 0, 0, 0, 0, 3)).engines, 2);

    // a band per engine: one engine, a 4K desktop in one tile (two would
    // only share it); unknown: 2
    CHECK_EQ(urdp::default_bands(kNvenc), 1);
    CHECK_EQ(urdp::default_bands(caps(4096, 4096, 65536, 145, 49, 3)), 3);
    CHECK_EQ(urdp::default_bands(caps(0, 0, 0)), 2);
    CHECK_EQ(split_tiles(3840, 2160, urdp::default_bands(kNvenc), kNvenc).size(), 1u);
    CHECK_EQ(split_tiles(7680, 2160, urdp::default_bands(kNvenc), kNvenc).size(), 2u);  // wider than 4096
    for (int w : {200, 640, 1000, 1920, 2560, 3840, 4112, 5120, 7680, 8192})
        for (int h : {100, 200, 480, 1080, 1117, 2160, 2880, 4320})
            for (int n : {1, 2, 3, 8, 32})
                for (const EncoderCaps& c : {EncoderCaps{}, caps(4096, 4096, 0), caps(4096, 4096, 36864),
                                             caps(0, 0, 36864), caps(16384, 16384, 0), caps(1920, 1080, 0),
                                             caps(2048, 2048, 8192), kNvenc, caps(0, 0, 0, 33, 17)})
                    check_tiles(w, h, n, c);

    // a cap split by rows; no cap stays none; the shares add up
    CHECK_EQ(band_bitrate(0, 540, 1080), 0u);
    CHECK_EQ(band_bitrate(30'000'000, 540, 1080), 15'000'000u);
    CHECK_EQ(band_bitrate(30'000'000, 1080, 1080), 30'000'000u);
    uint64_t sum = 0;
    for (const auto& band : split_bands(2168, 3))
        sum += band_bitrate(10'000'000, band.height, 2168);
    CHECK(sum <= 10'000'000u && sum >= 10'000'000u - 3);
    CHECK_EQ(band_bitrate(4'000'000'000u, 2160, 2160), 4'000'000'000u);  // no overflow
    return test_result();
}
