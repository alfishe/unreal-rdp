// SPDX-License-Identifier: GPL-3.0-or-later
#include "audio/audio_ring.h"

#include <algorithm>

namespace urdp {

AudioRing::AudioRing(uint32_t rate, uint32_t channels, uint32_t capacity_frames)
    : rate_(rate), channels_(channels), capacity_(std::max<uint32_t>(capacity_frames, 1))
{
}

uint64_t AudioRing::time_of(uint64_t frame) const
{
    // the last mark at or before the frame
    auto it = std::upper_bound(marks_.begin(), marks_.end(), frame,
                               [](uint64_t f, const Mark& m) { return f < m.frame; });
    const Mark& m = *(it - 1);
    return m.ns + (frame - m.frame) * 1'000'000'000ULL / rate_;
}

void AudioRing::drop_front(uint32_t frames)
{
    samples_.erase(samples_.begin(), samples_.begin() + static_cast<std::ptrdiff_t>(frames) * channels_);
    head_ += frames;
    while (marks_.size() > 1 && marks_[1].frame <= head_)
        marks_.pop_front();
}

void AudioRing::push(const int16_t* samples, uint32_t frames, uint64_t first_ns)
{
    if (!frames)
        return;
    std::lock_guard lk(mx_);
    const uint64_t at = head_ + samples_.size() / channels_;
    marks_.push_back({at, first_ns});
    samples_.insert(samples_.end(), samples, samples + static_cast<size_t>(frames) * channels_);
    const uint32_t held = static_cast<uint32_t>(samples_.size() / channels_);
    if (held > capacity_) {
        dropped_ += held - capacity_;
        drop_front(held - capacity_);
    }
}

bool AudioRing::pop(uint32_t frames, std::vector<int16_t>* out, uint64_t* first_ns)
{
    std::lock_guard lk(mx_);
    if (!frames || samples_.size() / channels_ < frames)
        return false;
    *first_ns = time_of(head_);
    const auto n = static_cast<std::ptrdiff_t>(frames) * channels_;
    out->assign(samples_.begin(), samples_.begin() + n);
    drop_front(frames);
    return true;
}

void AudioRing::clear()
{
    std::lock_guard lk(mx_);
    head_ += samples_.size() / channels_;
    samples_.clear();
    marks_.clear();
}

uint32_t AudioRing::frames() const
{
    std::lock_guard lk(mx_);
    return static_cast<uint32_t>(samples_.size() / channels_);
}

uint64_t AudioRing::dropped_frames() const
{
    std::lock_guard lk(mx_);
    return dropped_;
}

}  // namespace urdp
