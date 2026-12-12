// SPDX-License-Identifier: GPL-3.0-or-later
// The processes of a headless session, to end them with it.
//
// The session's child calls setsid(), so most of them share its session id.
// Some leave it with setsid() of their own (Chrome's crash handlers do, and
// go to init), so every process of the session also carries a tag in its
// environment, URDP_SESSION=NAME, inherited by whatever the session starts.
// A process is the session's if it is in the session or carries the tag
// (Chrome rewrites the environment its renderers show in /proc, they are
// found by the session id).
#pragma once

#include <string>
#include <sys/types.h>
#include <vector>

namespace urdp {

inline constexpr const char* kSessionTagVar = "URDP_SESSION";

// "URDP_SESSION=NAME"
std::string session_tag(const std::string& name);

// Processes in session `sid` or with the environment entry `tag` (from
// /proc; only the user's own processes show their environment).
std::vector<pid_t> session_members(pid_t sid, const std::string& tag);

void signal_session(pid_t sid, const std::string& tag, int sig);

// Shell code that, put in the background in the session's script, waits
// for end of file on fd 4 (the server's end of the pipe gone), then stops
// the session as above: SIGTERM, then SIGKILL once the others are gone or
// after 5 seconds. Leaves its own pid in $r.
std::string session_watch_script(const std::string& tag);

}  // namespace urdp
