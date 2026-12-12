// SPDX-License-Identifier: GPL-3.0-or-later
#include "session/session_procs.h"

#include <csignal>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <sstream>

namespace urdp {

std::string session_tag(const std::string& name) { return std::string(kSessionTagVar) + "=" + name; }

namespace {

bool has_entry(const std::filesystem::path& environ, const std::string& entry)
{
    std::ifstream f(environ, std::ios::binary);
    std::string e;
    while (std::getline(f, e, '\0'))
        if (e == entry)
            return true;
    return false;
}

}  // namespace

std::vector<pid_t> session_members(pid_t sid, const std::string& tag)
{
    std::vector<pid_t> out;
    const pid_t self = getpid();
    std::error_code ec;
    for (const auto& e : std::filesystem::directory_iterator("/proc", ec)) {
        const std::string name = e.path().filename().string();
        if (name.empty() || name.find_first_not_of("0123456789") != std::string::npos)
            continue;
        const auto pid = static_cast<pid_t>(std::stol(name));
        if (pid == self)
            continue;
        // "pid (comm) state ppid pgrp session ...", comm may hold spaces and
        // parentheses
        std::ifstream f(e.path() / "stat");
        std::string stat;
        std::getline(f, stat);
        const size_t close = stat.rfind(')');
        if (close == std::string::npos)
            continue;
        std::istringstream rest(stat.substr(close + 1));
        char state = 0;
        long ppid = 0, pgrp = 0, session = 0;
        if (!(rest >> state >> ppid >> pgrp >> session))
            continue;
        if (state == 'Z' && ppid != self)
            continue;  // gone, its parent has yet to reap it
        if (session == sid || (!tag.empty() && has_entry(e.path() / "environ", tag)))
            out.push_back(pid);
    }
    return out;
}

void signal_session(pid_t sid, const std::string& tag, int sig)
{
    for (pid_t p : session_members(sid, tag))
        kill(p, sig);
}

std::string session_watch_script(const std::string& tag)
{
    // me: this shell (read is a builtin, /proc/self is this shell).
    // k SIG: every process with the tag but this shell, then the session.
    // o: is any process with the tag left but this shell; the SIGKILL round
    // comes when none is or after 5 s, so a session that stops on SIGTERM
    // does not wait for this shell. One grep reads every environment (one
    // per process took seconds with a few thousand processes); the ones it
    // names are checked again, as the grep and its subshell had the tag too
    const std::string quoted = "'" + tag + "'";
    const std::string each = "for e in $(grep -lxzF " + quoted +
                             " /proc/[0-9]*/environ 2>/dev/null); do p=${e#/proc/}; p=${p%/environ}; "
                             "[ \"$p\" != \"$me\" ] && grep -qxzF " +
                             quoted + " \"$e\" 2>/dev/null && ";
    return "{ trap '' TERM; read _ <&4; read -r me _ </proc/self/stat; "
           "k() { " + each + "kill -$1 \"$p\" 2>/dev/null; done; pkill -$1 -s 0; }; "
           "o() { " + each + "return 0; done; return 1; }; "
           "k TERM; i=0; while [ $i -lt 50 ] && o; do sleep 0.1; i=$((i + 1)); done; k KILL; } & r=$!; ";
}

}  // namespace urdp
