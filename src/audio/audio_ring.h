// SPDX-License-Identifier: GPL-3.0-or-later
// Sound from the PipeWire thread to the connection: interleaved 16-bit
// samples with the time each block was played, taken out in blocks of a
// fixed length, each with the time of its first sample.
//
// Bounded: when the connection falls behind, the oldest sound is dropped
// (counted), so what is sent stays close to now.
#pragma once

#include <cstdint>
#include <deque>
#include <mutex>
#include <vector>

namespace urdp {

class AudioRing
{
public:
    AudioRing(uint32_t rate, uint32_t channels, uint32_t capacity_frames);

    // Producer: frames of interleaved samples, the first played at first_ns.
    void push(const int16_t* samples, uint32_t frames, uint64_t first_ns);
    // Consumer: exactly `frames` frames if that many are there; first_ns is
    // the time of the first one.
    bool pop(uint32_t frames, std::vector<int16_t>* out, uint64_t* first_ns);
    void clear();

    uint32_t frames() const;
    uint64_t dropped_frames() const;
    uint32_t rate() const { return rate_; }
    uint32_t channels() const { return channels_; }

private:
    struct Mark
    {
        uint64_t frame;  // index of the first frame of a pushed block
        uint64_t ns;
    };
    void drop_front(uint32_t frames);  // with mx_ held
    uint64_t time_of(uint64_t frame) const;

    const uint32_t rate_;
    const uint32_t channels_;
    const uint32_t capacity_;
    mutable std::mutex mx_;
    std::deque<int16_t> samples_;
    std::deque<Mark> marks_;  // ascending; the first one at or before head_
    uint64_t head_ = 0;       // index of the oldest frame held
    uint64_t dropped_ = 0;
};

}  // namespace urdp
