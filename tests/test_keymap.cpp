// SPDX-License-Identifier: GPL-3.0-or-later
#include <linux/input-event-codes.h>

#include "check.h"
#include "rdp/keymap.h"

using namespace urdp;

int main()
{
    // plain set 1 range maps one to one
    CHECK_EQ(scancode_to_evdev(0x01, 0), KEY_ESC);
    CHECK_EQ(scancode_to_evdev(0x1e, 0), KEY_A);
    CHECK_EQ(scancode_to_evdev(0x1d, 0), KEY_LEFTCTRL);
    CHECK_EQ(scancode_to_evdev(0x38, 0), KEY_LEFTALT);
    CHECK_EQ(scancode_to_evdev(0x45, 0), KEY_NUMLOCK);
    CHECK_EQ(scancode_to_evdev(0x57, 0), KEY_F11);
    CHECK_EQ(scancode_to_evdev(0x58, 0), KEY_F12);
    CHECK_EQ(scancode_to_evdev(0x56, 0), KEY_102ND);

    // extended keys
    CHECK_EQ(scancode_to_evdev(0x1d, kKbdFlagExtended), KEY_RIGHTCTRL);
    CHECK_EQ(scancode_to_evdev(0x38, kKbdFlagExtended), KEY_RIGHTALT);
    CHECK_EQ(scancode_to_evdev(0x48, kKbdFlagExtended), KEY_UP);
    CHECK_EQ(scancode_to_evdev(0x53, kKbdFlagExtended), KEY_DELETE);
    CHECK_EQ(scancode_to_evdev(0x5b, kKbdFlagExtended), KEY_LEFTMETA);
    CHECK_EQ(scancode_to_evdev(0x1c, kKbdFlagExtended), KEY_KPENTER);
    CHECK_EQ(scancode_to_evdev(0x35, kKbdFlagExtended), KEY_KPSLASH);
    // the release flag does not change the key
    CHECK_EQ(scancode_to_evdev(0x48, kKbdFlagExtended | kKbdFlagRelease), KEY_UP);
    CHECK_EQ(scancode_to_evdev(0x7f, kKbdFlagExtended), 0);

    // Pause: Ctrl with EXTENDED1, then 0x45 without flags
    KeyDecoder d;
    CHECK_EQ(d.decode(0x1d, kKbdFlagExtended1), 0);
    CHECK_EQ(d.decode(0x45, 0), KEY_PAUSE);
    CHECK_EQ(d.decode(0x1d, kKbdFlagExtended1 | kKbdFlagRelease), 0);
    CHECK_EQ(d.decode(0x45, kKbdFlagRelease), KEY_PAUSE);
    // NumLock alone stays NumLock
    CHECK_EQ(d.decode(0x45, 0), KEY_NUMLOCK);
    // a prefix followed by something else does not swallow it
    CHECK_EQ(d.decode(0x1d, kKbdFlagExtended1), 0);
    CHECK_EQ(d.decode(0x1e, 0), KEY_A);
    CHECK_EQ(d.decode(0x45, 0), KEY_NUMLOCK);
    return test_result();
}
