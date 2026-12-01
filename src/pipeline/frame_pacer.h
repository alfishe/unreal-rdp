// SPDX-License-Identifier: GPL-3.0-or-later
// Holds the frames sent to the frame rate ceiling (--fps).
//
// The compositor may draw faster than the rate wanted (mutter's headless
// virtual monitors do not hold clients to their refresh rate), and the
// frames it draws at that rate come with jitter around the period. Dropping
// every frame that comes sooner than one period after the last one (what
// mutter's own limit does) loses a fifth or more of them. This is a token
// bucket instead: time earns sending credit at the frame rate, up to a
// little more than one frame, and a frame that comes a bit early is sent
// once the credit is there (due_ns()), not dropped. Over any second it
// sends no more than the rate, and as many when frames come that fast.
// After a pause (longer than the burst allowed) the frames go on the grid
// they were on before: the client times its refreshes against it.
#pragma once

#include <cstdint>

namespace urdp {

// What a shift the client asks for moves the grid by: half of it (the
// client's reading has frames sent before the last step in it too, they
// were on the way, and jitter: all of it would overshoot), at most a
// quarter period.
int64_t phase_step(int64_t shift_ns, uint64_t interval_ns);

class FramePacer
{
public:
    explicit FramePacer(int fps) { set_fps(fps); }

    void set_fps(int fps);
    // Takes the credit for one frame at now_ns, if there is enough.
    bool take(uint64_t now_ns);
    // When take() succeeds next, from now_ns on.
    uint64_t due_ns(uint64_t now_ns) const;
    // Moves the sending grid: the next frame (and the ones after) goes ns
    // later (< 0: earlier), as a client asks for to have frames come just
    // before its refreshes (rdp/vsync_channel.h). Nothing before the first.
    void shift(int64_t ns);
    // Forgets the past: the next frame goes at once.
    void reset() { started_ = false; }

    uint64_t interval_ns() const { return interval_ns_; }

private:
    uint64_t credit_at(uint64_t now_ns) const;
    uint64_t interval_ns_ = 0;
    uint64_t cap_ns_ = 0;  // most credit kept: a burst of at most this much
    uint64_t credit_ns_ = 0;
    uint64_t last_ns_ = 0;
    bool started_ = false;
};

}  // namespace urdp
