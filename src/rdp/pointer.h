// SPDX-License-Identifier: GPL-3.0-or-later
// Pointer shapes: from the compositor's cursor metadata (PipeWire
// SPA_META_Cursor) to RDP pointer updates ([MS-RDPBCGR] 2.2.9.1.1.4).
//
// The client draws the pointer itself, so it follows the local mouse with
// no delay and is not part of the video.
#pragma once

#include <cstddef>
#include <cstdint>
#include <list>
#include <vector>

namespace urdp {

// Straight (not premultiplied) alpha, BGRA bytes, top-down rows.
struct CursorImage
{
    int width = 0;  // 0: no pointer shown
    int height = 0;
    int hot_x = 0;
    int hot_y = 0;
    std::vector<uint8_t> bgra;

    bool visible() const { return width > 0 && height > 0; }
    bool operator==(const CursorImage&) const = default;
};

struct CursorMeta
{
    bool valid = false;      // false: the buffer says nothing about the pointer
    int x = 0;               // position in the stream
    int y = 0;
    bool has_image = false;  // the shape changed; image holds the new one
    CursorImage image;
};

// Largest side the parser accepts; compositors send at most 384.
inline constexpr int kMaxCursorSide = 1024;

// Parses a struct spa_meta_cursor of `size` bytes (the meta's own size, the
// bitmap lives inside it). The bitmap may be RGBA, BGRA, ARGB or ABGR with
// premultiplied alpha, as mutter sends it. A hotspot outside the bitmap is
// moved to its nearest edge. False if the data is malformed or in another
// format; *out is then empty.
bool parse_cursor_meta(const void* data, size_t size, CursorMeta* out);

// TS_POINTERATTRIBUTE / TS_LARGEPOINTERATTRIBUTE content for 32 bpp.
struct RdpPointer
{
    uint16_t width = 0;
    uint16_t height = 0;
    uint16_t hot_x = 0;
    uint16_t hot_y = 0;
    std::vector<uint8_t> xor_mask;  // BGRA, bottom-up
    std::vector<uint8_t> and_mask;  // 1 bpp, rows padded to 2 bytes, bottom-up

    bool operator==(const RdpPointer&) const = default;
};

// Encodes a visible image. Sides longer than max_side (96 for the plain
// pointer update, 384 with the large pointer capability) are cropped
// around the hotspot. Fully transparent pixels get the AND bit and a zero
// XOR value, so clients that ignore alpha still draw them transparent.
RdpPointer rdp_pointer(const CursorImage& img, int max_side);

// Client pointer cache ([MS-RDPBCGR] 2.2.7.1.5): which shapes the client
// holds in which slot, least recently used slot replaced first.
class PointerCache
{
public:
    explicit PointerCache(size_t slots) : slots_(slots) {}

    struct Slot
    {
        uint16_t index = 0;
        bool hit = false;  // the client has this shape: a cached update will do
    };
    // Slot for p. On a miss the slot now belongs to p and the caller must
    // send the shape with that index.
    Slot use(const RdpPointer& p);
    size_t size() const { return entries_.size(); }

private:
    struct Entry
    {
        uint16_t index;
        uint64_t hash;
        RdpPointer pointer;
    };
    size_t slots_;
    std::list<Entry> entries_;  // most recently used first
};

}  // namespace urdp
