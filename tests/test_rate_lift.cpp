// SPDX-License-Identifier: GPL-3.0-or-later
#include "capture/rate_lift.h"
#include "check.h"

using namespace urdp;

namespace {

void test_lift_after_first_frame()
{
    RateLift r(120, true);
    CHECK(r.offer_fps() == 120 && !r.lifted() && r.lifted_fps() == 1000);
    CHECK(!r.on_frame());  // no format yet
    r.on_format(120, true);
    CHECK(r.on_frame());  // the monitor exists at 120 Hz: lift
    CHECK(r.lifted() && r.offer_fps() == 1000);
    r.on_format(1000, true);  // the lifted format agreed
    for (int i = 0; i < 100; i++)
        CHECK(!r.on_frame());
    CHECK(r.lifted());
}

void test_resize_goes_back_first()
{
    RateLift r(120, true);
    r.on_format(120, true);
    CHECK(r.on_frame());
    r.on_format(1000, true);
    r.on_resize();
    CHECK(r.offer_fps() == 120 && !r.lifted());
    // frames of the old size still come: no lift before the new size is there
    CHECK(!r.on_frame());
    r.on_format(120, false);  // the old size again
    CHECK(!r.on_frame());
    r.on_format(1000, true);  // not the monitor rate
    CHECK(!r.on_frame());
    r.on_format(120, true);
    CHECK(r.on_frame() && r.lifted());
}

void test_limits()
{
    // mutter's own bound of 1000, whatever the monitor's rate
    RateLift low(60, true);
    CHECK(low.lifted_fps() == 1000);
    RateLift high(600, true);
    CHECK(high.lifted_fps() == 1000);
    // 1000 itself has nothing to lift
    RateLift top(1000, true);
    top.on_format(1000, true);
    CHECK(!top.on_frame() && top.offer_fps() == 1000);
    // disabled (--keep-rate-limit, real monitors)
    RateLift off(144, false);
    off.on_format(144, true);
    CHECK(!off.on_frame() && !off.lifted() && off.offer_fps() == 144);
}

}  // namespace

int main()
{
    test_lift_after_first_frame();
    test_resize_goes_back_first();
    test_limits();
    return test_result();
}
