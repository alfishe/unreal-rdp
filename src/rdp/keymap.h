// SPDX-License-Identifier: GPL-3.0-or-later
// RDP keyboard scancodes (set 1, with the extended flags of the RDP fast
// path / slow path keyboard events) to Linux evdev key codes.
#pragma once

#include <cstdint>

namespace urdp {

constexpr uint16_t kKbdFlagExtended = 0x0100;   // KBD_FLAGS_EXTENDED
constexpr uint16_t kKbdFlagExtended1 = 0x0200;  // KBD_FLAGS_EXTENDED1
constexpr uint16_t kKbdFlagRelease = 0x8000;    // KBD_FLAGS_RELEASE

// Returns the evdev code, 0 for keys without a mapping.
int scancode_to_evdev(uint8_t scancode, uint16_t flags);

// Stateful decoder for the keyboard event stream. Pause arrives as Ctrl
// (0x1d) with EXTENDED1 followed by 0x45 without flags, which alone would be
// NumLock; the pair becomes KEY_PAUSE.
class KeyDecoder
{
public:
    // Returns the evdev code or 0 if the event is to be dropped.
    int decode(uint8_t scancode, uint16_t flags);

private:
    bool pause_prefix_ = false;
};

}  // namespace urdp
