// SPDX-License-Identifier: GPL-3.0-or-later
// The time base of the timestamps sent with pictures and with sound, so the
// client can play them in step: milliseconds since local midnight, of the
// moment the picture was drawn / the sound was played on the server.
//
// [MS-RDPEGFX] 2.2.2.11 Start Frame packs it as hours:minutes:seconds:ms;
// [MS-RDPEA] 2.2.3.10 Wave2 carries it as dwAudioTimeStamp, unpacked. Both
// come from CLOCK_MONOTONIC (the compositor's and PipeWire's clock).
#pragma once

#include <cstdint>

namespace urdp {

constexpr uint32_t kMsPerDay = 86'400'000;

// CLOCK_MONOTONIC nanoseconds -> ms since local midnight
uint32_t ms_of_day(uint64_t monotonic_ns);
uint64_t monotonic_now_ns();

// [MS-RDPEGFX] 2.2.2.11 timestamp: hours (bits 22..31), minutes (16..21),
// seconds (10..15), milliseconds (0..9)
uint32_t pack_gfx_timestamp(uint32_t ms_of_day);
uint32_t unpack_gfx_timestamp(uint32_t ts);

// b - a in ms on a clock that wraps at midnight, in -12 h .. +12 h
int32_t day_ms_diff(uint32_t a, uint32_t b);

}  // namespace urdp
