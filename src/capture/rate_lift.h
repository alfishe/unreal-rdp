// SPDX-License-Identifier: GPL-3.0-or-later
// Frame rate negotiation with mutter's virtual monitors.
//
// mutter (46) takes two things from the maximum frame rate a ScreenCast
// stream negotiates: the refresh rate of the virtual monitor, set when the
// monitor is created or changes size, and a limit that drops every frame
// coming sooner than 1/max after the previous one, applied to every
// negotiation. Frames come with jitter around the period (and headless
// virtual monitors do not even hold the drawing to their refresh rate), so
// that limit drops many: 4K at 120 Hz arrived at ~94 fps.
//
// So the stream first agrees on the monitor's rate (the monitor gets that
// refresh rate), then, once a frame came at that format, offers mutter's
// highest (1000) at the same size: the monitor keeps its refresh rate, and
// every frame drawn comes through; the server's own pacing
// (pipeline/frame_pacer.h) sends the newest one at its rate. Any limit
// between leaves a source rate that beats with the frame rate sent: at
// twice a 60 Hz refresh mutter passed ~108 fps of an animation drawn at
// 260, so of the frames sent at 60 a fifth were one source frame (9 ms of
// motion) apart instead of two (18 ms), a visible hitch ten times a second.
// Unlimited, the frames sent are at most one drawn frame (~4 ms) off their
// time. A size change goes back to the monitor rate first.
#pragma once

#include <cstdint>

namespace urdp {

class RateLift
{
public:
    // monitor_fps: the refresh rate wanted. Disabled: always offers it.
    RateLift(int monitor_fps, bool enabled) : monitor_fps_(monitor_fps), enabled_(enabled) {}

    // The maximum frame rate to offer now.
    int offer_fps() const { return lifted_ ? lifted_fps() : monitor_fps_; }
    static constexpr int kMaxFps = 1000;  // mutter's own bound
    int lifted_fps() const { return kMaxFps; }

    // A format was agreed: size_wanted is false while a requested size is
    // not there yet.
    void on_format(int max_fps, bool size_wanted);
    // A new size is asked for: back to the monitor rate (offer_fps()).
    void on_resize();
    // A frame arrived. True: offer_fps() changed, negotiate again.
    bool on_frame();

    bool lifted() const { return lifted_; }

private:
    int monitor_fps_;
    bool enabled_;
    bool lifted_ = false;
    bool ready_ = false;  // the agreed format is the monitor's, at the wanted size
};

}  // namespace urdp
