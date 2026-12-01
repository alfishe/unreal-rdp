// SPDX-License-Identifier: GPL-3.0-or-later
#include "rdp/refresh_request.h"

#include <set>
#include <string>
#include <strings.h>

#include "check.h"

using namespace urdp;

namespace {

int ask(const std::set<std::string>& channels)
{
    return requested_refresh([&](const char* n) {
        for (const auto& c : channels)
            if (strcasecmp(c.c_str(), n) == 0)
                return true;
        return false;
    });
}

// the rate from the channel name; none, other channels, the edges, case,
// several (the highest), names that only look alike
void test_requested()
{
    CHECK_EQ(ask({}), 0);
    CHECK_EQ(ask({"drdynvc", "rdpsnd", "cliprdr"}), 0);
    CHECK_EQ(ask({"drdynvc", "urhz60"}), 60);
    CHECK_EQ(ask({"urhz144"}), 144);
    CHECK_EQ(ask({"urhz1"}), 1);
    CHECK_EQ(ask({"urhz999"}), 999);
    CHECK_EQ(ask({"URHZ75"}), 75);
    CHECK_EQ(ask({"urhz60", "urhz120"}), 120);
    CHECK_EQ(ask({"urhz0", "urhz1000", "urhz", "urhzx", "urhz060"}), 0);
}

// the client's wish, else the fallback; never above --fps, never below 1
void test_monitor()
{
    CHECK_EQ(monitor_refresh(0, 60, 144), 60);
    CHECK_EQ(monitor_refresh(120, 60, 144), 120);
    CHECK_EQ(monitor_refresh(240, 60, 144), 144);
    CHECK_EQ(monitor_refresh(144, 60, 144), 144);
    CHECK_EQ(monitor_refresh(0, 144, 60), 60);
    CHECK_EQ(monitor_refresh(1, 60, 144), 1);
    CHECK_EQ(monitor_refresh(0, 0, 144), 1);
    CHECK_EQ(monitor_refresh(-5, 75, 144), 75);
}

}  // namespace

int main()
{
    test_requested();
    test_monitor();
    return test_result();
}
