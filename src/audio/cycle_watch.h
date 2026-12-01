// SPDX-License-Identifier: GPL-3.0-or-later
// Watches the length of the sound graph's cycles. The sink asks PipeWire
// for short cycles (node.latency), but anything in the user's session can
// force longer ones for the whole graph: xrdp's PipeWire module, for one,
// sets clock.force-quantum to 2048 frames (43 ms) on every xrdp login, and
// it stays until PipeWire restarts. Sound then reaches the server in bursts
// of that length, and every client queues that much more. This tells, once
// per change, when the cycles stay longer than asked, and when they are
// back (docs/user/tuning/audio.md).
#pragma once

#include <cstdint>
#include <optional>
#include <string>

namespace urdp {

class CycleWatch
{
public:
    // asked: frames per cycle asked for; settle: cycles of one length
    // before it counts (a cycle can be short or long once)
    CycleWatch(uint32_t asked, uint32_t rate, uint32_t settle = 50) : asked_(asked), rate_(rate), settle_(settle) {}

    // a cycle of `frames`; a message to log when the steady length changed
    std::optional<std::string> cycle(uint32_t frames)
    {
        if (frames == 0)
            return std::nullopt;
        if (frames != run_frames_) {
            run_frames_ = frames;
            run_ = 0;
        }
        if (++run_ != settle_ || frames == steady_)
            return std::nullopt;
        const bool was_long = steady_ > asked_;
        steady_ = frames;
        const double ms = 1000.0 * frames / rate_;
        if (frames > asked_)
            return "sound: PipeWire runs cycles of " + std::to_string(frames) + " frames (" + fmt(ms) +
                   " ms), " + std::to_string(asked_) +
                   " asked for: something forces the quantum (pw-metadata -n settings: clock.force-quantum; "
                   "xrdp's PipeWire module sets 2048), sound comes in bursts and every client is that much later. "
                   "Fix: pw-metadata -n settings 0 clock.force-quantum 0 (docs/user/tuning/audio.md)";
        if (was_long)
            return "sound: PipeWire cycles are back to " + std::to_string(frames) + " frames (" + fmt(ms) + " ms)";
        return std::nullopt;
    }

    // the steady length is longer than asked
    bool too_long() const { return steady_ > asked_; }

private:
    static std::string fmt(double ms)
    {
        const long tenths = static_cast<long>(ms * 10 + 0.5);
        return std::to_string(tenths / 10) + "." + std::to_string(tenths % 10);
    }

    const uint32_t asked_;
    const uint32_t rate_;
    const uint32_t settle_;
    uint32_t run_frames_ = 0;
    uint32_t run_ = 0;
    uint32_t steady_ = 0;
};

}  // namespace urdp
