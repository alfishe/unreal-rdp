// SPDX-License-Identifier: GPL-3.0-or-later
#include "check.h"
#include "rdp/client_quirks.h"

using urdp::client_avc444_luma_only;

int main()
{
    // Windows App on macOS: AVC420 only
    CHECK(client_avc444_luma_only(6));
    // unspecified (urdpc), Windows (mstsc), Macintosh (FreeRDP's macOS
    // client), UNIX (FreeRDP): AVC444 as advertised
    CHECK(!client_avc444_luma_only(0));
    CHECK(!client_avc444_luma_only(1));
    CHECK(!client_avc444_luma_only(3));
    CHECK(!client_avc444_luma_only(4));
    return test_result();
}
