// SPDX-License-Identifier: GPL-3.0-or-later
// The client's display rhythm: a static virtual channel "urvsync" that
// urdpc asks for along with its refresh (refresh_request.h).
//
// The server sends at the client's refresh rate, evenly, on its own clock,
// which drifts against the client's refreshes: frames come ever closer to
// the moment a refresh takes the newest one, then some make it and some do
// not (a step of none, then of two). The client says how much later (or
// earlier) frames should go to come just before those moments; the server
// moves its sending grid by half of it at a time, at most a quarter period
// (Pipeline::shift_phase). Standard clients do not ask for the channel.
//
// The server sends one message when it opens the channel (shift 0): its
// hello, without which the client sends nothing (a standard server gives
// every channel asked for an id, also those it has no use for).
//
// Message (little endian), version 1:
//   u32 version (1)
//   i32 shift_us: send this much later (< 0: earlier)
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace urdp {

inline constexpr const char* kVsyncChannelName = "urvsync";
inline constexpr uint32_t kVsyncVersion = 1;

inline std::array<uint8_t, 8> vsync_message(int32_t shift_us)
{
    std::array<uint8_t, 8> m{};
    for (int i = 0; i < 4; i++) {
        m[i] = static_cast<uint8_t>(kVsyncVersion >> (8 * i));
        m[4 + i] = static_cast<uint8_t>(static_cast<uint32_t>(shift_us) >> (8 * i));
    }
    return m;
}

inline std::optional<int32_t> parse_vsync_message(const uint8_t* p, size_t n)
{
    if (!p || n < 8)
        return std::nullopt;
    uint32_t v = 0, s = 0;
    for (int i = 0; i < 4; i++) {
        v |= static_cast<uint32_t>(p[i]) << (8 * i);
        s |= static_cast<uint32_t>(p[4 + i]) << (8 * i);
    }
    if (v != kVsyncVersion)
        return std::nullopt;
    return static_cast<int32_t>(s);
}

}  // namespace urdp
