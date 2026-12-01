// SPDX-License-Identifier: GPL-3.0-or-later
#include "rdp/pointer.h"

#include <algorithm>
#include <cstring>

#include <spa/buffer/meta.h>
#include <spa/param/video/raw.h>

namespace urdp {

namespace {

// Byte positions of B, G, R, A in one pixel of the given format.
bool channel_order(uint32_t format, int pos[4])
{
    switch (format) {
    case SPA_VIDEO_FORMAT_RGBA: pos[0] = 2; pos[1] = 1; pos[2] = 0; pos[3] = 3; return true;
    case SPA_VIDEO_FORMAT_BGRA: pos[0] = 0; pos[1] = 1; pos[2] = 2; pos[3] = 3; return true;
    case SPA_VIDEO_FORMAT_ARGB: pos[0] = 3; pos[1] = 2; pos[2] = 1; pos[3] = 0; return true;
    case SPA_VIDEO_FORMAT_ABGR: pos[0] = 1; pos[1] = 2; pos[2] = 3; pos[3] = 0; return true;
    default: return false;
    }
}

uint8_t unpremultiply(uint8_t c, uint8_t a)
{
    if (a == 0)
        return 0;
    return static_cast<uint8_t>(std::min(255u, (c * 255u + a / 2u) / a));
}

uint64_t fnv1a(uint64_t h, const uint8_t* p, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        h ^= p[i];
        h *= 0x100000001b3ULL;
    }
    return h;
}

uint64_t hash_of(const RdpPointer& p)
{
    const uint16_t head[4] = {p.width, p.height, p.hot_x, p.hot_y};
    uint64_t h = fnv1a(0xcbf29ce484222325ULL, reinterpret_cast<const uint8_t*>(head), sizeof(head));
    h = fnv1a(h, p.xor_mask.data(), p.xor_mask.size());
    return fnv1a(h, p.and_mask.data(), p.and_mask.size());
}

}  // namespace

bool parse_cursor_meta(const void* data, size_t size, CursorMeta* out)
{
    *out = {};
    spa_meta_cursor cur;
    if (!data || size < sizeof(cur))
        return false;
    std::memcpy(&cur, data, sizeof(cur));
    if (!spa_meta_cursor_is_valid(&cur))
        return true;  // nothing new
    CursorMeta m;
    m.valid = true;
    m.x = cur.position.x;
    m.y = cur.position.y;
    if (cur.bitmap_offset == 0) {
        *out = m;
        return true;
    }
    spa_meta_bitmap bm;
    if (cur.bitmap_offset < sizeof(cur) || cur.bitmap_offset > size ||
        size - cur.bitmap_offset < sizeof(bm))
        return false;
    const auto* base = static_cast<const uint8_t*>(data) + cur.bitmap_offset;
    const size_t avail = size - cur.bitmap_offset;  // bytes from the bitmap meta on
    std::memcpy(&bm, base, sizeof(bm));
    if (bm.format == 0) {  // no new bitmap
        *out = m;
        return true;
    }
    m.has_image = true;
    if (bm.offset == 0 || bm.size.width == 0 || bm.size.height == 0) {
        *out = m;  // invisible pointer
        return true;
    }
    int pos[4];
    if (!channel_order(bm.format, pos))
        return false;
    if (bm.size.width > kMaxCursorSide || bm.size.height > kMaxCursorSide)
        return false;
    const size_t w = bm.size.width;
    const size_t h = bm.size.height;
    if (bm.stride <= 0 || static_cast<size_t>(bm.stride) < w * 4 || bm.offset < sizeof(bm) ||
        bm.offset > avail)
        return false;
    const size_t stride = static_cast<size_t>(bm.stride);
    if ((avail - bm.offset) < stride * (h - 1) + w * 4)
        return false;
    CursorImage& img = m.image;
    img.width = static_cast<int>(w);
    img.height = static_cast<int>(h);
    // RDP has no hotspot outside the shape
    img.hot_x = std::clamp(cur.hotspot.x, 0, img.width - 1);
    img.hot_y = std::clamp(cur.hotspot.y, 0, img.height - 1);
    img.bgra.resize(w * h * 4);
    const uint8_t* src = base + bm.offset;
    for (size_t y = 0; y < h; y++) {
        const uint8_t* s = src + y * stride;
        uint8_t* d = img.bgra.data() + y * w * 4;
        for (size_t x = 0; x < w; x++, s += 4, d += 4) {
            const uint8_t a = s[pos[3]];
            d[0] = unpremultiply(s[pos[0]], a);
            d[1] = unpremultiply(s[pos[1]], a);
            d[2] = unpremultiply(s[pos[2]], a);
            d[3] = a;
        }
    }
    *out = std::move(m);
    return true;
}

RdpPointer rdp_pointer(const CursorImage& img, int max_side)
{
    RdpPointer p;
    if (!img.visible() || max_side <= 0)
        return p;
    const int w = std::min(img.width, max_side);
    const int h = std::min(img.height, max_side);
    // Keep the hotspot inside the cropped part, centred where possible.
    const int x0 = std::clamp(img.hot_x - w / 2, 0, img.width - w);
    const int y0 = std::clamp(img.hot_y - h / 2, 0, img.height - h);
    p.width = static_cast<uint16_t>(w);
    p.height = static_cast<uint16_t>(h);
    p.hot_x = static_cast<uint16_t>(std::clamp(img.hot_x - x0, 0, w - 1));
    p.hot_y = static_cast<uint16_t>(std::clamp(img.hot_y - y0, 0, h - 1));

    const size_t and_stride = ((static_cast<size_t>(w) + 15) / 16) * 2;
    p.xor_mask.assign(static_cast<size_t>(w) * h * 4, 0);
    p.and_mask.assign(and_stride * h, 0);
    for (int y = 0; y < h; y++) {
        const uint8_t* s = img.bgra.data() + ((static_cast<size_t>(y0 + y) * img.width + x0) * 4);
        const size_t row = static_cast<size_t>(h - 1 - y);  // bottom-up
        uint8_t* d = p.xor_mask.data() + row * w * 4;
        uint8_t* a = p.and_mask.data() + row * and_stride;
        for (int x = 0; x < w; x++, s += 4, d += 4) {
            if (s[3] == 0) {
                a[x / 8] |= static_cast<uint8_t>(0x80 >> (x % 8));
                continue;
            }
            std::memcpy(d, s, 4);
        }
    }
    return p;
}

PointerCache::Slot PointerCache::use(const RdpPointer& p)
{
    const uint64_t h = hash_of(p);
    for (auto it = entries_.begin(); it != entries_.end(); ++it) {
        if (it->hash == h && it->pointer == p) {
            entries_.splice(entries_.begin(), entries_, it);
            return {entries_.front().index, true};
        }
    }
    const size_t slots = std::max<size_t>(slots_, 1);
    uint16_t index;
    if (entries_.size() < slots) {
        index = static_cast<uint16_t>(entries_.size());
    } else {
        index = entries_.back().index;
        entries_.pop_back();
    }
    entries_.push_front({index, h, p});
    return {index, false};
}

}  // namespace urdp
