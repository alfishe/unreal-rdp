// SPDX-License-Identifier: GPL-3.0-or-later
// Waiting for the GPU to finish the copies out of a compositor buffer.
#pragma once

namespace urdp {

// Blocks until every GL command issued so far has executed: the compositor
// may draw into its buffer again as soon as it is queued back. A busy GPU
// (shared with other processes) is waited for, with a warning after 50 ms;
// FALSE: not done after a second, or the wait failed: the copies may hold
// garbage and must not be used. GL thread.
bool wait_for_gpu_copies();

}  // namespace urdp
