// SPDX-License-Identifier: GPL-3.0-or-later
#include "check.h"
#include "pipeline/band_layout.h"

using urdp::band_bitrate;
using urdp::split_bands;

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
