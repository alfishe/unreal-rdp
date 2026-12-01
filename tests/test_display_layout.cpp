// SPDX-License-Identifier: GPL-3.0-or-later
#include "rdp/display_layout.h"

#include "check.h"

using namespace urdp;

namespace {

void test_primary()
{
    // the primary monitor decides, wherever it is in the list
    CHECK(desktop_size_for({{0, 0, 0, 1024, 768}, {1, 1024, 0, 1920, 1080}}) == (DesktopSize{1920, 1080}));
    // none marked: the first
    CHECK(desktop_size_for({{0, 0, 0, 1280, 720}, {0, 1280, 0, 800, 600}}) == (DesktopSize{1280, 720}));
    CHECK(!desktop_size_for({}));
}

void test_limits()
{
    CHECK(desktop_size_for({{1, 0, 0, 200, 200}}) == (DesktopSize{200, 200}));
    CHECK(!desktop_size_for({{1, 0, 0, 199, 600}}));
    CHECK(!desktop_size_for({{1, 0, 0, 800, 199}}));
    CHECK(!desktop_size_for({{1, 0, 0, 8193, 600}}));
    CHECK(!desktop_size_for({{1, 0, 0, 800, 8193}}));
    CHECK(!desktop_size_for({{1, 0, 0, 0, 0}}));
    // odd sizes become even
    CHECK(desktop_size_for({{1, 0, 0, 1281, 721}}) == (DesktopSize{1280, 720}));
    // wider than the encoder takes: as wide as it takes
    CHECK(desktop_size_for({{1, 0, 0, 5120, 1440}}) == (DesktopSize{4096, 1440}));
    CHECK(desktop_size_for({{1, 0, 0, 8192, 8192}}, 2000) == (DesktopSize{2000, 8192}));
    CHECK(desktop_size_for({{1, 0, 0, 3000, 400}}, 2001) == (DesktopSize{2000, 400}));
}

}  // namespace

int main()
{
    test_primary();
    test_limits();
    return test_result();
}
