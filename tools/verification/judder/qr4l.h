// SPDX-License-Identifier: GPL-3.0-or-later
// A QR code of one shape, enough for a test application's stamp: version 4
// (33 x 33 modules), error correction L, byte mode (up to 78 bytes), mask 0.
// ISO/IEC 18004. Checked against ZXing and OpenCV by qr_check.py (beside this file).
#pragma once

#include <array>
#include <cstdint>
#include <cstring>
#include <string>

namespace qr4l {

constexpr int kSize = 33;
constexpr int kMaxBytes = 78;
constexpr int kData = 80, kEc = 20;  // codewords, one block
using Matrix = std::array<std::array<uint8_t, kSize>, kSize>;  // [row][column], 1: dark

inline uint8_t gf_mul(uint8_t a, uint8_t b)
{
    int r = 0;
    for (int i = 7; i >= 0; i--) {
        r = (r << 1) ^ ((r >> 7) * 0x11D);
        r ^= ((b >> i) & 1) * a;
    }
    return static_cast<uint8_t>(r);
}

inline Matrix encode(const std::string& text)
{
    const size_t len = text.size() < kMaxBytes ? text.size() : kMaxBytes;
    // mode 0100, 8 bit length, the bytes, terminator, then 0xEC 0x11
    std::array<uint8_t, kData + kEc> cw{};
    size_t bit = 0;
    auto put = [&](unsigned v, int n) {
        for (int i = n - 1; i >= 0; i--, bit++)
            cw[bit / 8] = static_cast<uint8_t>(cw[bit / 8] | (((v >> i) & 1) << (7 - bit % 8)));
    };
    put(4, 4);
    put(static_cast<unsigned>(len), 8);
    for (size_t i = 0; i < len; i++)
        put(static_cast<uint8_t>(text[i]), 8);
    put(0, 4);
    for (size_t i = (bit + 7) / 8, k = 0; i < kData; i++, k++)
        cw[i] = k % 2 ? 0x11 : 0xEC;
    // Reed-Solomon: the remainder by the generator of degree kEc
    std::array<uint8_t, kEc> gen{};
    gen[kEc - 1] = 1;
    uint8_t root = 1;
    for (int i = 0; i < kEc; i++) {
        for (int j = 0; j < kEc; j++) {
            gen[j] = gf_mul(gen[j], root);
            if (j + 1 < kEc)
                gen[j] ^= gen[j + 1];
        }
        root = gf_mul(root, 2);
    }
    std::array<uint8_t, kEc> rem{};
    for (int i = 0; i < kData; i++) {
        const uint8_t f = static_cast<uint8_t>(cw[i] ^ rem[0]);
        std::memmove(rem.data(), rem.data() + 1, kEc - 1);
        rem[kEc - 1] = 0;
        for (int j = 0; j < kEc; j++)
            rem[j] ^= gf_mul(gen[j], f);
    }
    for (int i = 0; i < kEc; i++)
        cw[kData + i] = rem[i];

    Matrix m{};
    std::array<std::array<bool, kSize>, kSize> fixed{};
    auto set = [&](int r, int c, bool dark) {
        m[r][c] = dark;
        fixed[r][c] = true;
    };
    for (int i = 0; i < kSize; i++) {  // timing
        set(6, i, i % 2 == 0);
        set(i, 6, i % 2 == 0);
    }
    const int finders[3][2] = {{3, 3}, {3, kSize - 4}, {kSize - 4, 3}};  // with their separators
    for (const auto& f : finders)
        for (int dr = -4; dr <= 4; dr++)
            for (int dc = -4; dc <= 4; dc++) {
                const int r = f[0] + dr, c = f[1] + dc;
                const int d = std::abs(dr) > std::abs(dc) ? std::abs(dr) : std::abs(dc);
                if (r >= 0 && r < kSize && c >= 0 && c < kSize)
                    set(r, c, d != 2 && d != 4);
            }
    for (int dr = -2; dr <= 2; dr++)  // alignment
        for (int dc = -2; dc <= 2; dc++)
            set(26 + dr, 26 + dc, (std::abs(dr) > std::abs(dc) ? std::abs(dr) : std::abs(dc)) != 1);
    // format: level L, mask 0
    const unsigned fmt = 0x77C4;
    auto fb = [&](int i) { return ((fmt >> i) & 1) != 0; };
    for (int i = 0; i <= 5; i++)
        set(8, i, fb(14 - i));
    set(8, 7, fb(8));
    set(8, 8, fb(7));
    set(7, 8, fb(6));
    for (int i = 0; i <= 5; i++)
        set(5 - i, 8, fb(5 - i));
    for (int i = 0; i <= 6; i++)
        set(kSize - 1 - i, 8, fb(14 - i));
    for (int i = 0; i <= 7; i++)
        set(8, kSize - 8 + i, fb(7 - i));
    set(kSize - 8, 8, true);
    // the codewords in two-column zigzags from the bottom right, mask 0
    size_t n = 0;
    bool up = true;
    for (int col = kSize - 1; col > 0; col -= 2, up = !up) {
        if (col == 6)
            col--;
        for (int i = 0; i < kSize; i++) {
            const int r = up ? kSize - 1 - i : i;
            for (int c = col; c >= col - 1; c--) {
                if (fixed[r][c])
                    continue;
                bool dark = n < cw.size() * 8 && ((cw[n / 8] >> (7 - n % 8)) & 1);
                n++;
                m[r][c] = dark != ((r + c) % 2 == 0);
            }
        }
    }
    return m;
}

}  // namespace qr4l
