// SPDX-License-Identifier: GPL-3.0-or-later
#include "rdp/pointer.h"

#include <algorithm>
#include <cstring>
#include <vector>

#include <spa/buffer/meta.h>
#include <spa/param/video/raw.h>

#include "check.h"

using namespace urdp;

namespace {

// A spa_meta_cursor with a bitmap of w x h pixels (4 bytes each, rows of
// `stride` bytes) right after the bitmap meta, the way mutter lays it out.
struct MetaBuilder
{
    uint32_t id = 1;
    int x = 10, y = 20, hot_x = 1, hot_y = 2;
    bool with_bitmap = true;
    uint32_t format = SPA_VIDEO_FORMAT_RGBA;
    uint32_t w = 2, h = 2;
    int32_t stride = 8;
    uint32_t pixel_offset = sizeof(spa_meta_bitmap);
    std::vector<uint8_t> pixels;  // stride * h

    std::vector<uint8_t> build() const
    {
        spa_meta_cursor c{};
        c.id = id;
        c.position = {x, y};
        c.hotspot = {hot_x, hot_y};
        c.bitmap_offset = with_bitmap ? sizeof(spa_meta_cursor) : 0;
        std::vector<uint8_t> out(sizeof(c));
        std::memcpy(out.data(), &c, sizeof(c));
        if (!with_bitmap)
            return out;
        spa_meta_bitmap b{};
        b.format = format;
        b.size = {w, h};
        b.stride = stride;
        b.offset = pixel_offset;
        const size_t at = out.size();
        out.resize(at + sizeof(b));
        std::memcpy(out.data() + at, &b, sizeof(b));
        out.resize(at + std::max<size_t>(sizeof(b), pixel_offset));
        out.insert(out.end(), pixels.begin(), pixels.end());
        return out;
    }
};

void test_invalid_id_says_nothing()
{
    MetaBuilder mb;
    mb.id = 0;
    const auto d = mb.build();
    CursorMeta m;
    CHECK(parse_cursor_meta(d.data(), d.size(), &m));
    CHECK(!m.valid);
    CHECK(!m.has_image);
}

void test_position_only()
{
    MetaBuilder mb;
    mb.with_bitmap = false;
    mb.x = -5;
    mb.y = 700;
    const auto d = mb.build();
    CursorMeta m;
    CHECK(parse_cursor_meta(d.data(), d.size(), &m));
    CHECK(m.valid);
    CHECK_EQ(m.x, -5);
    CHECK_EQ(m.y, 700);
    CHECK(!m.has_image);
}

void test_rgba_premultiplied()
{
    MetaBuilder mb;
    // RGBA premultiplied: opaque red, half transparent white, transparent, half blue
    mb.pixels = {255, 0, 0, 255, 128, 128, 128, 128, 0, 0, 0, 0, 0, 0, 64, 128};
    const auto d = mb.build();
    CursorMeta m;
    CHECK(parse_cursor_meta(d.data(), d.size(), &m));
    CHECK(m.valid);
    CHECK(m.has_image);
    CHECK_EQ(m.image.width, 2);
    CHECK_EQ(m.image.height, 2);
    CHECK_EQ(m.image.hot_x, 1);
    CHECK_EQ(m.image.hot_y, 1);  // 2 is outside a 2 pixel high bitmap
    const std::vector<uint8_t> want = {0, 0, 255, 255, 255, 255, 255, 128, 0, 0, 0, 0, 128, 0, 0, 128};
    CHECK(m.image.bgra == want);
}

void test_other_orders_and_stride()
{
    // one pixel wide, two rows, 4 bytes of row padding
    const uint8_t px[2][4] = {{10, 20, 30, 255}, {40, 50, 60, 255}};  // R G B A
    struct
    {
        uint32_t format;
        int r, g, b, a;
    } kFormats[] = {
        {SPA_VIDEO_FORMAT_BGRA, 2, 1, 0, 3},
        {SPA_VIDEO_FORMAT_ARGB, 1, 2, 3, 0},
        {SPA_VIDEO_FORMAT_ABGR, 3, 2, 1, 0},
    };
    for (const auto& f : kFormats) {
        MetaBuilder mb;
        mb.format = f.format;
        mb.w = 1;
        mb.stride = 8;
        mb.hot_y = 0;
        mb.pixels.assign(16, 0xEE);
        for (int y = 0; y < 2; y++) {
            mb.pixels[y * 8 + f.r] = px[y][0];
            mb.pixels[y * 8 + f.g] = px[y][1];
            mb.pixels[y * 8 + f.b] = px[y][2];
            mb.pixels[y * 8 + f.a] = px[y][3];
        }
        const auto d = mb.build();
        CursorMeta m;
        CHECK(parse_cursor_meta(d.data(), d.size(), &m));
        const std::vector<uint8_t> want = {30, 20, 10, 255, 60, 50, 40, 255};
        CHECK(m.image.bgra == want);
    }
}

void test_invisible_and_unchanged()
{
    MetaBuilder mb;
    mb.w = 0;
    mb.h = 0;
    auto d = mb.build();
    CursorMeta m;
    CHECK(parse_cursor_meta(d.data(), d.size(), &m));
    CHECK(m.has_image);
    CHECK(!m.image.visible());

    mb = {};
    mb.pixel_offset = 0;  // no image data
    d = mb.build();
    CHECK(parse_cursor_meta(d.data(), d.size(), &m));
    CHECK(m.has_image);
    CHECK(!m.image.visible());

    mb = {};
    mb.format = 0;  // no new bitmap
    d = mb.build();
    CHECK(parse_cursor_meta(d.data(), d.size(), &m));
    CHECK(m.valid);
    CHECK(!m.has_image);
}

void test_malformed()
{
    CursorMeta m;
    CHECK(!parse_cursor_meta(nullptr, 0, &m));
    MetaBuilder mb;
    mb.pixels.assign(16, 1);
    auto good = mb.build();
    CHECK(!parse_cursor_meta(good.data(), sizeof(spa_meta_cursor) - 1, &m));
    // truncated pixels: one byte short
    CHECK(!parse_cursor_meta(good.data(), good.size() - 1, &m));
    CHECK(!m.valid);
    CHECK(parse_cursor_meta(good.data(), good.size(), &m));

    auto bad = mb;
    bad.stride = 7;  // less than a row
    auto d = bad.build();
    CHECK(!parse_cursor_meta(d.data(), d.size(), &m));
    bad = mb;
    bad.stride = -8;
    d = bad.build();
    CHECK(!parse_cursor_meta(d.data(), d.size(), &m));
    bad = mb;
    bad.format = SPA_VIDEO_FORMAT_RGB;
    d = bad.build();
    CHECK(!parse_cursor_meta(d.data(), d.size(), &m));
    bad = mb;
    bad.w = kMaxCursorSide + 1;
    d = bad.build();
    CHECK(!parse_cursor_meta(d.data(), d.size(), &m));
    bad = mb;
    bad.pixel_offset = 4;  // inside the bitmap meta
    d = bad.build();
    CHECK(!parse_cursor_meta(d.data(), d.size(), &m));
    // pixel offset beyond the data
    bad = mb;
    d = bad.build();
    spa_meta_bitmap b;
    std::memcpy(&b, d.data() + sizeof(spa_meta_cursor), sizeof(b));
    b.offset = 0xFFFFFFF0;
    std::memcpy(d.data() + sizeof(spa_meta_cursor), &b, sizeof(b));
    CHECK(!parse_cursor_meta(d.data(), d.size(), &m));
    // bitmap offset inside the cursor meta, and past the end
    d = mb.build();
    spa_meta_cursor c;
    std::memcpy(&c, d.data(), sizeof(c));
    c.bitmap_offset = 4;
    std::memcpy(d.data(), &c, sizeof(c));
    CHECK(!parse_cursor_meta(d.data(), d.size(), &m));
    c.bitmap_offset = static_cast<uint32_t>(d.size());
    std::memcpy(d.data(), &c, sizeof(c));
    CHECK(!parse_cursor_meta(d.data(), d.size(), &m));
    // exactly the size of the bitmap meta past the cursor meta, no pixels room
    c.bitmap_offset = sizeof(spa_meta_cursor);
    std::memcpy(d.data(), &c, sizeof(c));
    CHECK(!parse_cursor_meta(d.data(), sizeof(spa_meta_cursor) + sizeof(spa_meta_bitmap) - 1, &m));
}

CursorImage solid(int w, int h, int hx, int hy)
{
    CursorImage img;
    img.width = w;
    img.height = h;
    img.hot_x = hx;
    img.hot_y = hy;
    img.bgra.resize(static_cast<size_t>(w) * h * 4);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            uint8_t* p = &img.bgra[(static_cast<size_t>(y) * w + x) * 4];
            p[0] = static_cast<uint8_t>(x);
            p[1] = static_cast<uint8_t>(y);
            p[2] = 7;
            p[3] = 255;
        }
    return img;
}

void test_rdp_pointer_masks()
{
    // 3x2: top row opaque, bottom row: transparent, opaque, transparent
    CursorImage img = solid(3, 2, 2, 1);
    img.bgra[(3 + 0) * 4 + 3] = 0;
    img.bgra[(3 + 0) * 4 + 0] = 99;  // colour under zero alpha must not leak
    img.bgra[(3 + 2) * 4 + 3] = 0;
    const RdpPointer p = rdp_pointer(img, 96);
    CHECK_EQ(p.width, 3);
    CHECK_EQ(p.height, 2);
    CHECK_EQ(p.hot_x, 2);
    CHECK_EQ(p.hot_y, 1);
    CHECK_EQ(p.xor_mask.size(), 24u);
    CHECK_EQ(p.and_mask.size(), 4u);  // 2 bytes per row
    // bottom-up: first stored row is the image's bottom row
    CHECK_EQ(p.and_mask[0], 0xA0);
    CHECK_EQ(p.and_mask[1], 0);
    CHECK_EQ(p.and_mask[2], 0);
    CHECK_EQ(p.and_mask[3], 0);
    const std::vector<uint8_t> bottom = {0, 0, 0, 0, 1, 1, 7, 255, 0, 0, 0, 0};
    CHECK(std::vector<uint8_t>(p.xor_mask.begin(), p.xor_mask.begin() + 12) == bottom);
    const std::vector<uint8_t> top = {0, 0, 7, 255, 1, 0, 7, 255, 2, 0, 7, 255};
    CHECK(std::vector<uint8_t>(p.xor_mask.begin() + 12, p.xor_mask.end()) == top);
}

void test_rdp_pointer_and_mask_padding()
{
    CursorImage img = solid(17, 1, 0, 0);
    img.bgra[16 * 4 + 3] = 0;
    const RdpPointer p = rdp_pointer(img, 96);
    CHECK_EQ(p.and_mask.size(), 4u);  // 17 bits round up to two 16 bit words
    CHECK_EQ(p.and_mask[2], 0x80);
    CHECK_EQ(p.and_mask[0], 0);
}

void test_rdp_pointer_crop()
{
    // 200x10, hotspot near the right edge: crop keeps it inside
    CursorImage img = solid(200, 10, 190, 3);
    RdpPointer p = rdp_pointer(img, 96);
    CHECK_EQ(p.width, 96);
    CHECK_EQ(p.height, 10);
    CHECK_EQ(p.hot_x, 190 - (200 - 96));
    CHECK_EQ(p.hot_y, 3);
    // leftmost kept column is 104: bottom row is the stored first row
    CHECK_EQ(p.xor_mask[0], 104);
    // hotspot in the middle: centred
    img = solid(200, 200, 100, 100);
    p = rdp_pointer(img, 96);
    CHECK_EQ(p.hot_x, 48);
    CHECK_EQ(p.hot_y, 48);
    CHECK_EQ(p.xor_mask[0], 52);       // x0 = 100 - 48
    CHECK_EQ(p.xor_mask[1], 52 + 95);  // bottom row y = y0 + 95
    // hotspot at the origin
    p = rdp_pointer(solid(200, 200, 0, 0), 384);
    CHECK_EQ(p.width, 200);
    p = rdp_pointer(solid(200, 200, 0, 0), 96);
    CHECK_EQ(p.hot_x, 0);
    CHECK_EQ(p.xor_mask[0], 0);
}

void test_rdp_pointer_invisible()
{
    const RdpPointer p = rdp_pointer(CursorImage{}, 96);
    CHECK_EQ(p.width, 0);
    CHECK(p.xor_mask.empty());
    CHECK_EQ(rdp_pointer(solid(4, 4, 0, 0), 0).width, 0);
}

void test_cache()
{
    PointerCache c(2);
    const RdpPointer a = rdp_pointer(solid(2, 2, 0, 0), 96);
    const RdpPointer b = rdp_pointer(solid(3, 2, 0, 0), 96);
    const RdpPointer d = rdp_pointer(solid(4, 2, 0, 0), 96);
    auto s = c.use(a);
    CHECK(!s.hit);
    CHECK_EQ(s.index, 0);
    s = c.use(b);
    CHECK(!s.hit);
    CHECK_EQ(s.index, 1);
    s = c.use(a);
    CHECK(s.hit);
    CHECK_EQ(s.index, 0);
    // b is least recently used now and gives up its slot
    s = c.use(d);
    CHECK(!s.hit);
    CHECK_EQ(s.index, 1);
    s = c.use(a);
    CHECK(s.hit);
    CHECK_EQ(s.index, 0);
    s = c.use(b);
    CHECK(!s.hit);
    CHECK_EQ(s.index, 1);  // d was older than a
    CHECK_EQ(c.size(), 2u);

    // same size, one pixel different: not a hit
    RdpPointer a2 = a;
    a2.xor_mask[0] ^= 1;
    CHECK(!c.use(a2).hit);
    // hotspot differs
    RdpPointer a3 = a;
    a3.hot_x = 1;
    CHECK(!c.use(a3).hit);

    PointerCache none(0);  // client without a cache: slot 0 every time
    CHECK_EQ(none.use(a).index, 0);
    CHECK(none.use(a).hit);
    s = none.use(b);
    CHECK_EQ(s.index, 0);
    CHECK(!s.hit);
    CHECK(!none.use(a).hit);  // b took the only slot
}

}  // namespace

int main()
{
    test_invalid_id_says_nothing();
    test_position_only();
    test_rgba_premultiplied();
    test_other_orders_and_stride();
    test_invisible_and_unchanged();
    test_malformed();
    test_rdp_pointer_masks();
    test_rdp_pointer_and_mask_padding();
    test_rdp_pointer_crop();
    test_rdp_pointer_invisible();
    test_cache();
    return test_result();
}
