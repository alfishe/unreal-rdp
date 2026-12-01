// SPDX-License-Identifier: GPL-3.0-or-later
// On a fatal signal (SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT): one report
// to stderr, which is the server's log: the signal, the faulting address,
// the thread's name and a backtrace. Then the signal's default action, so
// that the process still dies of it (exit status, core dump).
#pragma once

namespace urdp {

// Once, early in main(), before other threads start.
void install_crash_handler();

}  // namespace urdp
