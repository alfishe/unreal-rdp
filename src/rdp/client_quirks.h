// SPDX-License-Identifier: GPL-3.0-or-later
// What some clients advertise but do not decode. Each rule names the client
// and what it does; ServerConfig::client_quirks turns them all off (A/B).
#pragma once

#include <cstdint>

namespace urdp {

// osMajorType of the client's General Capability Set ([MS-RDPBCGR] 2.2.7.1.1)
constexpr uint32_t kOsMajorTypeOsx = 6;

// Clients that take AVC444 as AVC420 only. Microsoft's Windows App on macOS
// advertises graphics pipeline 10.7 without AVC_DISABLED, so AVC444 is legal,
// but its AVC444 decoder decodes the main (luma) view only: a command with
// LC 1 goes through its AVC420 path, LC 2 (colour detail) is dropped, and
// LC 0 hands everything after the first 4 bytes, both bitstreams, to
// VideoToolbox as one sample, which fails on the first frame (the client
// disconnects, error 0x200d). It sends osMajorType 6 (OSX); FreeRDP's macOS
// client sends 3 (Macintosh) and decodes AVC444.
inline bool client_avc444_luma_only(uint32_t os_major_type)
{
    return os_major_type == kOsMajorTypeOsx;
}

}  // namespace urdp
