// SPDX-License-Identifier: GPL-3.0-or-later
#include "rdp/keymap.h"

#include <cstddef>

#include <linux/input-event-codes.h>

namespace urdp {
namespace {

struct Pair
{
    uint8_t sc;
    uint16_t code;
};

constexpr Pair kExtended[] = {
    {0x1c, KEY_KPENTER},  {0x1d, KEY_RIGHTCTRL}, {0x35, KEY_KPSLASH},
    {0x37, KEY_SYSRQ},    {0x38, KEY_RIGHTALT},  {0x47, KEY_HOME},
    {0x48, KEY_UP},       {0x49, KEY_PAGEUP},    {0x4b, KEY_LEFT},
    {0x4d, KEY_RIGHT},    {0x4f, KEY_END},       {0x50, KEY_DOWN},
    {0x51, KEY_PAGEDOWN}, {0x52, KEY_INSERT},    {0x53, KEY_DELETE},
    {0x5b, KEY_LEFTMETA}, {0x5c, KEY_RIGHTMETA}, {0x5d, KEY_COMPOSE},
    {0x5e, KEY_POWER},    {0x5f, KEY_SLEEP},     {0x63, KEY_WAKEUP},
    {0x10, KEY_PREVIOUSSONG}, {0x19, KEY_NEXTSONG}, {0x20, KEY_MUTE},
    {0x22, KEY_PLAYPAUSE}, {0x24, KEY_STOPCD},   {0x2e, KEY_VOLUMEDOWN},
    {0x30, KEY_VOLUMEUP}, {0x32, KEY_HOMEPAGE},  {0x6a, KEY_BACK},
    {0x69, KEY_FORWARD},
};

constexpr Pair kOther[] = {
    {0x54, KEY_SYSRQ}, {0x56, KEY_102ND}, {0x57, KEY_F11},  {0x58, KEY_F12},
    {0x70, KEY_KATAKANAHIRAGANA}, {0x73, KEY_RO}, {0x79, KEY_HENKAN},
    {0x7b, KEY_MUHENKAN}, {0x7d, KEY_YEN}, {0xf1, KEY_HANGEUL}, {0xf2, KEY_HANJA},
};

template <size_t N>
int lookup(const Pair (&table)[N], uint8_t sc)
{
    for (const auto& p : table)
        if (p.sc == sc)
            return p.code;
    return 0;
}

}  // namespace

int scancode_to_evdev(uint8_t scancode, uint16_t flags)
{
    if (flags & kKbdFlagExtended1)
        return 0;
    if (flags & kKbdFlagExtended)
        return lookup(kExtended, scancode);
    if (scancode >= 1 && scancode <= 83)
        return scancode;  // set 1 and evdev agree on this range
    return lookup(kOther, scancode);
}

int KeyDecoder::decode(uint8_t scancode, uint16_t flags)
{
    if ((flags & kKbdFlagExtended1) && scancode == 0x1d) {
        pause_prefix_ = true;
        return 0;
    }
    if (pause_prefix_) {
        pause_prefix_ = false;
        if (scancode == 0x45 && !(flags & kKbdFlagExtended))
            return KEY_PAUSE;
    }
    return scancode_to_evdev(scancode, flags);
}

}  // namespace urdp
