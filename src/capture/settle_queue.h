// SPDX-License-Identifier: GPL-3.0-or-later
// Which compositor buffers to use while their drawing may still be going
// on, without waiting on the capture thread.
//
// Without fences on the buffers (NVIDIA) a buffer is used settle_ns after
// its stamp (dmabuf_sync.h). That wait was a sleep on the PipeWire thread:
// with an app drawing 300 frames a second the thread slept nearly all the
// time, and the frame pacer's timer, run there, went off only with a later
// frame, so frames were sent when they came, unevenly (micro-judder).
//
// Now a buffer waits here instead. At most two are kept: the oldest one
// not yet settled (pending) and the newest. A newer one replaces the
// newest, never the pending one, so frames keep coming even when the app
// draws faster than settle_ns (each would otherwise be replaced before it
// is settled). When the pending one settles, the newest goes instead if it
// has settled too.
#pragma once

#include <cstdint>
#include <vector>

namespace urdp {

class SettleQueue
{
public:
    struct Actions
    {
        void* use = nullptr;            // hand on now
        std::vector<void*> give_back;   // back to the compositor unused
        uint64_t timer_ns = 0;          // call fire() then (0: no timer)
    };

    // A buffer came, settled at due_ns.
    Actions arrive(void* buf, uint64_t due_ns, uint64_t now_ns);
    // The timer went off.
    Actions fire(uint64_t now_ns);
    // The compositor took the buffer away: forgotten, not given back.
    void remove(void* buf);
    // Everything kept, to give back (stop, format change).
    std::vector<void*> clear();

    size_t kept() const { return (pending_.buf ? 1 : 0) + (newest_.buf ? 1 : 0); }

private:
    struct Slot
    {
        void* buf = nullptr;
        uint64_t due_ns = 0;
    };
    Slot pending_;
    Slot newest_;
};

}  // namespace urdp
