// SPDX-License-Identifier: GPL-3.0-or-later
#include "capture/dmabuf_sync.h"

#include <fcntl.h>
#include <gbm.h>
#include <unistd.h>

#include <cstdio>

#include "check.h"

using namespace urdp;

namespace {

void test_not_a_dmabuf()
{
    int p[2];
    CHECK(pipe(p) == 0);
    CHECK(wait_for_dmabuf_writes(p[0], 10) == DmaBufWait::Unsupported);
    close(p[0]);
    close(p[1]);
    CHECK(wait_for_dmabuf_writes(-1, 10) == DmaBufWait::Unsupported);
}

// A fresh buffer from the GPU: nothing writes to it.
void test_idle_dmabuf()
{
    const int dri = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
    if (dri < 0) {
        std::printf("skipped: no render node\n");
        return;
    }
    gbm_device* dev = gbm_create_device(dri);
    gbm_bo* bo = dev ? gbm_bo_create(dev, 64, 64, GBM_FORMAT_XRGB8888, GBM_BO_USE_RENDERING) : nullptr;
    if (!bo) {
        std::printf("skipped: no GBM buffer\n");
    } else {
        const int fd = gbm_bo_get_fd(bo);
        CHECK(fd >= 0);
        const DmaBufWait w = wait_for_dmabuf_writes(fd, 100);
        CHECK(w == DmaBufWait::Idle);
        std::printf("fresh buffer: %s\n", to_string(w));
        close(fd);
        gbm_bo_destroy(bo);
    }
    if (dev)
        gbm_device_destroy(dev);
    close(dri);
}

void test_settle()
{
    const uint64_t ms = 1'000'000;
    CHECK(settle_wait_ns(100 * ms, 100 * ms, 4 * ms) == 4 * ms);  // just stamped
    CHECK(settle_wait_ns(100 * ms, 101 * ms, 4 * ms) == 3 * ms);
    CHECK(settle_wait_ns(100 * ms, 104 * ms, 4 * ms) == 0);  // old enough
    CHECK(settle_wait_ns(100 * ms, 200 * ms, 4 * ms) == 0);
    CHECK(settle_wait_ns(0, 100 * ms, 4 * ms) == 4 * ms);  // no stamp: the full time
    CHECK(settle_wait_ns(300 * ms, 100 * ms, 4 * ms) == 4 * ms);  // stamp ahead: not trusted
    CHECK(settle_wait_ns(100 * ms, 100 * ms, 0) == 0);  // off
}

}  // namespace

int main()
{
    test_settle();
    test_not_a_dmabuf();
    test_idle_dmabuf();
    return test_result();
}
