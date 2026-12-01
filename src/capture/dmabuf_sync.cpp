// SPDX-License-Identifier: GPL-3.0-or-later
#include "capture/dmabuf_sync.h"

#include <cerrno>

#include <linux/dma-buf.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <unistd.h>

namespace urdp {

DmaBufWait wait_for_dmabuf_writes(int fd, int timeout_ms)
{
    // DMA_BUF_SYNC_READ: the fences a reader has to wait for, the writes
    dma_buf_export_sync_file req{};
    req.flags = DMA_BUF_SYNC_READ;
    req.fd = -1;
    int r;
    do {
        r = ioctl(fd, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &req);
    } while (r < 0 && (errno == EINTR || errno == EAGAIN));
    if (r < 0 || req.fd < 0)
        return DmaBufWait::Unsupported;
    pollfd p{req.fd, POLLIN, 0};
    DmaBufWait result = DmaBufWait::Idle;
    if (poll(&p, 1, 0) != 1) {
        int n;
        do {
            n = poll(&p, 1, timeout_ms);
        } while (n < 0 && errno == EINTR);
        result = n == 1 ? DmaBufWait::Waited : DmaBufWait::TimedOut;
    }
    close(req.fd);
    return result;
}

uint64_t settle_wait_ns(uint64_t pts_ns, uint64_t now_ns, uint64_t settle_ns)
{
    if (pts_ns == 0 || pts_ns > now_ns)  // unknown, or a clock that is not ours
        return settle_ns;
    const uint64_t age = now_ns - pts_ns;
    return age >= settle_ns ? 0 : settle_ns - age;
}

const char* to_string(DmaBufWait w)
{
    switch (w) {
    case DmaBufWait::Idle: return "idle";
    case DmaBufWait::Waited: return "waited";
    case DmaBufWait::TimedOut: return "timed out";
    case DmaBufWait::Unsupported: return "unsupported";
    }
    return "?";
}

}  // namespace urdp
