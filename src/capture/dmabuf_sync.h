// SPDX-License-Identifier: GPL-3.0-or-later
// Waiting for a DMA-BUF's pending writes before reading it.
//
// The compositor hands a buffer over as soon as it has queued the GPU work
// that draws into it, not when that work is done. Read too early, the buffer
// still holds what was drawn into it the last time round (a frame from a few
// frames back), and that frame shows up between two new ones: a flicker. The
// writes are fences on the DMA-BUF (implicit sync); DMA_BUF_IOCTL_EXPORT_SYNC_FILE
// (Linux 6.0) hands them out as a sync file to wait on.
//
// Not every driver fences its writes: NVIDIA's do not show up on the
// DMA-BUF, and mutter 46 with PipeWire 1.0 has no explicit sync either. Then
// the only remedy is time: the buffer is read no earlier than a few
// milliseconds after the compositor stamped it. On a GTX 980 Ti with a 4K
// desktop 1 ms still let old frames through now and then, 3 ms and more did
// not (tests/integration/window_flicker.sh).
#pragma once

#include <cstdint>

namespace urdp {

enum class DmaBufWait {
    Idle,         // nothing pending
    Waited,       // pending writes finished within the timeout
    TimedOut,     // still writing after the timeout
    Unsupported,  // not a DMA-BUF, or the kernel cannot export its fences
};

DmaBufWait wait_for_dmabuf_writes(int fd, int timeout_ms);

const char* to_string(DmaBufWait w);

// How long to wait before reading a buffer that the compositor stamped at
// pts_ns (CLOCK_MONOTONIC, 0 if unknown) when it is now_ns: until settle_ns
// after the stamp, never longer than settle_ns.
uint64_t settle_wait_ns(uint64_t pts_ns, uint64_t now_ns, uint64_t settle_ns);

}  // namespace urdp
