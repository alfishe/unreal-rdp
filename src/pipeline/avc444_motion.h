// SPDX-License-Identifier: GPL-3.0-or-later
// AVC444 colour detail while the picture moves, and when it stops.
//
// An AVC444 frame costs the encoder two views (the main one and the
// auxiliary one with the colour detail): with a busy GPU encoder half the
// frame rate of AVC420. While the picture moves the eye does not see the
// detail (video is 4:2:0 anyway), so frames that come one right after the
// other go without it, as AVC420 frames of the same H.264 stream. Once no
// frame came for a while the last one's auxiliary view goes after it
// (an AVC444 frame with LC 2, colour only): a still picture always ends in
// full colour. A frame that comes alone (typing, a blinking cursor, a
// click) goes in full colour at once.
//
// Frames coming fast are not always motion: a player showing a still
// picture, or a paused video, may have the compositor draw the same
// picture at its frame rate. What changed is in the size of the last
// frame's main view (a P picture of an unchanged screen is a few hundred
// bytes, of moving content tens of kilobytes): frames after one that
// changed little (less than still_bytes) go in full colour too, however
// fast they come. (An AVC420 frame replaces the colour detail a client
// has, so frames that keep coming must carry it themselves.)
//
// Once in motion, the frames stay without the detail until they have
// changed little for settle_ns (or stop coming): content whose changes
// hover around still_bytes would otherwise switch between full and 4:2:0
// colour from frame to frame, which flickers (and the full colour frames,
// twice the encoder work, make the frame times uneven).
//
// Everything a client gets is in [MS-RDPEGFX]: AVC420 frames on the
// surface, AVC444 frames with both views (LC 0) or with the colour detail
// alone (LC 2), all of them regular, acknowledged frames.
//
// One thread (the pipeline's).
#pragma once

#include <cstddef>
#include <cstdint>

namespace urdp {

class Avc444Motion
{
public:
    struct Config
    {
        bool adaptive = true;                 // false: every frame in full colour
        uint64_t motion_gap_ns = 50'000'000;  // a frame this soon after the last one: in motion
        uint64_t settle_ns = 50'000'000;      // no frame for this long: the picture stands
        size_t still_bytes = 1024;            // a main view smaller than this: little changed
    };

    Avc444Motion() : Avc444Motion(Config{}) {}
    explicit Avc444Motion(Config cfg) : cfg_(cfg) {}

    // A frame goes out at now_ns: true with its colour detail (both views),
    // false without (in motion; its detail is due later, refine_due_ns()).
    // last_main_bytes: the size of the last encoded frame's main view
    // (all bands), kUnknown for none yet or an IDR (no measure of change).
    static constexpr size_t kUnknown = static_cast<size_t>(-1);
    bool full_colour(uint64_t now_ns, size_t last_main_bytes = kUnknown);
    // When the last frame's colour detail is due (it went without, and no
    // frame came after it); 0: nothing due.
    uint64_t refine_due_ns() const { return pending_ ? last_ns_ + cfg_.settle_ns : 0; }
    // The last frame's colour detail went out.
    void refined() { pending_ = false; }
    size_t still_bytes() const { return cfg_.still_bytes; }
    // The stream starts anew (new client, new size): the next frame comes
    // alone.
    void reset()
    {
        started_ = false;
        pending_ = false;  // (and out of motion: the next frame comes alone)
    }

private:
    Config cfg_;
    uint64_t last_ns_ = 0;
    bool started_ = false;
    bool pending_ = false;
    bool moving_ = false;           // in motion: frames without the detail
    bool little_run_ = false;       // the frames since little_since_ns_ changed little
    uint64_t little_since_ns_ = 0;
};

}  // namespace urdp
