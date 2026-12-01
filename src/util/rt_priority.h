// SPDX-License-Identifier: GPL-3.0-or-later
// Thread priority without root, through rtkit (org.freedesktop.RealtimeKit1
// on the system bus), as PipeWire and PulseAudio do.
//
// The sound path must not wait behind other work on a loaded host: with
// every core busy (builds, 100+ runnable processes) a thread of the normal
// class at nice 0 gets its turn late and sound blocks reach the client late
// (its buffer runs dry: crackles, gaps).
//
// rtkit grants SCHED_RR up to MaxRealtimePriority (20 by default) only to a
// process whose RLIMIT_RTTIME is at most RTTimeUSecMax (200 ms): a realtime
// thread that runs that long without sleeping gets SIGXCPU (and SIGKILL past
// the hard limit). make_thread_realtime() lowers the limit first; use it only
// for threads that do short work per wake-up. make_thread_high_priority()
// lowers the nice level (down to MinNiceLevel, -15 by default): no limit, for
// threads that may run longer.
#pragma once

#include <sys/types.h>

#include <string>

namespace urdp {

// the calling thread's kernel id
pid_t current_tid();

// SCHED_RR at `priority` (clamped to what rtkit allows) for thread `tid` of
// this process. False with *err set if rtkit is not there or refuses.
bool make_thread_realtime(pid_t tid, int priority, std::string* err);

// nice level `nice` (clamped to what rtkit allows) for thread `tid` of this
// process.
bool make_thread_high_priority(pid_t tid, int nice, std::string* err);

}  // namespace urdp
