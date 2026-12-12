// SPDX-License-Identifier: GPL-3.0-or-later
// The end of a headless session's processes (session_procs.h): a session of
// sh with a child in the session, one that left it with setsid() but carries
// the tag (as Chrome's crash handlers do), and a stranger that left it and
// has no tag. The first two are the session's and end with it, through the
// server's stop and through the watcher when the server is gone (end of
// file on fd 4); the stranger is left alone.
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <fstream>
#include <string>
#include <vector>

#include "check.h"
#include "session/session_procs.h"

using namespace urdp;

namespace {

const std::string kTag = session_tag("urdp-test-" + std::to_string(getpid()));

bool alive(pid_t p)
{
    std::ifstream f("/proc/" + std::to_string(p) + "/stat");
    std::string stat;
    if (!std::getline(f, stat))
        return false;
    const size_t close = stat.rfind(')');
    return close != std::string::npos && close + 2 < stat.size() && stat[close + 2] != 'Z';
}

// how long a stopped session's processes may take: generous, the test host
// runs loaded (load average over 100 seen) and they only need to go
constexpr int kGone = 10000;

bool gone_within(pid_t p, int ms)
{
    for (int i = 0; i < ms / 20 && alive(p); i++)
        usleep(20000);
    return !alive(p);
}

bool has(const std::vector<pid_t>& v, pid_t p) { return std::find(v.begin(), v.end(), p) != v.end(); }

struct Session
{
    pid_t sid = -1;         // the sh, session leader
    pid_t inside = -1;      // child in the session
    pid_t escaped = -1;     // own session, with the tag
    pid_t stranger = -1;    // own session, no tag
    int watch = -1;         // write end of fd 4, with the watcher
};

// `watcher`: the session runs session_watch_script() on fd 4
Session start(bool watcher)
{
    Session s;
    int out[2], alive_pipe[2];
    CHECK(pipe(out) == 0 && pipe(alive_pipe) == 0);
    // the pids on fd 5, which none of them keeps
    std::string script =
        "exec 1>/dev/null; "
        "sleep 300 5>&- & echo $! >&5; "
        "setsid sh -c 'echo $$ >&5; exec sleep 301 5>&-' & "
        "env -u " + std::string(kSessionTagVar) + " setsid sh -c 'echo $$ >&5; exec sleep 302 5>&-' & "
        "exec 5>&-; ";
    if (watcher)
        script += session_watch_script(kTag) + "exec 4<&-; ";
    script += "wait";
    s.sid = fork();
    if (s.sid == 0) {
        setsid();
        // out of the way of 4 and 5 first
        const int o = fcntl(out[1], F_DUPFD, 10), a = fcntl(alive_pipe[0], F_DUPFD, 10);
        for (int fd : {out[0], out[1], alive_pipe[0], alive_pipe[1]})
            close(fd);
        dup2(o, 5);
        if (watcher)
            dup2(a, 4);
        close(o);
        close(a);
        putenv(const_cast<char*>(kTag.c_str()));
        execlp("sh", "sh", "-c", script.c_str(), static_cast<char*>(nullptr));
        _exit(127);
    }
    close(out[1]);
    close(alive_pipe[0]);
    s.watch = alive_pipe[1];
    std::string text;
    char buf[256];
    ssize_t n;
    while ((n = read(out[0], buf, sizeof buf)) > 0)
        text.append(buf, static_cast<size_t>(n));
    close(out[0]);
    // the order of the two setsid children's lines is not fixed: tell them
    // apart by their commands
    std::vector<pid_t> pids;
    size_t pos = 0;
    while (pos < text.size()) {
        const size_t nl = text.find('\n', pos);
        pids.push_back(static_cast<pid_t>(std::stol(text.substr(pos, nl - pos))));
        pos = nl == std::string::npos ? text.size() : nl + 1;
    }
    CHECK_EQ(pids.size(), size_t{3});
    if (pids.size() != 3)
        return s;
    s.inside = pids[0];
    for (int i = 1; i < 3; i++) {
        // the sh -c has exec'd sleep by now or is about to: wait for it
        std::string cmd;
        for (int k = 0; k < 100; k++) {
            std::ifstream f("/proc/" + std::to_string(pids[static_cast<size_t>(i)]) + "/cmdline");
            std::getline(f, cmd);
            if (cmd.starts_with("sleep"))
                break;
            usleep(10000);
        }
        (cmd.find("302") != std::string::npos ? s.stranger : s.escaped) = pids[static_cast<size_t>(i)];
    }
    return s;
}

void finish(Session& s)
{
    if (s.stranger > 0)
        kill(s.stranger, SIGKILL);
    for (pid_t p : {s.inside, s.escaped})
        if (p > 0 && alive(p))
            kill(p, SIGKILL);
    if (s.watch >= 0)
        close(s.watch);
    if (s.sid > 0) {
        kill(s.sid, SIGKILL);
        waitpid(s.sid, nullptr, 0);
    }
}

void test_members()
{
    Session s = start(false);
    const auto all = session_members(s.sid, kTag);
    CHECK(has(all, s.sid));
    CHECK(has(all, s.inside));
    CHECK(has(all, s.escaped));
    CHECK(!has(all, s.stranger));
    CHECK(!has(all, getpid()));
    // by the session id alone the escaped one is missed: what leaked
    const auto by_sid = session_members(s.sid, "");
    CHECK(has(by_sid, s.inside));
    CHECK(!has(by_sid, s.escaped));
    finish(s);
}

// the server's stop: signal, the session's processes go, the stranger stays
void test_stop()
{
    Session s = start(false);
    const pid_t sid = s.sid;
    signal_session(sid, kTag, SIGTERM);
    CHECK(gone_within(s.inside, kGone));
    CHECK(gone_within(s.escaped, kGone));
    waitpid(sid, nullptr, 0);
    s.sid = -1;
    CHECK(alive(s.stranger));
    CHECK(session_members(sid, kTag).empty());
    finish(s);
}

// the server gone: the watcher sees end of file and ends the session
void test_watcher()
{
    Session s = start(true);
    usleep(200000);
    CHECK(alive(s.inside) && alive(s.escaped));
    const auto closed = std::chrono::steady_clock::now();
    close(s.watch);
    s.watch = -1;
    CHECK(gone_within(s.inside, kGone));
    CHECK(gone_within(s.escaped, kGone));
    int status = 0;
    for (int i = 0; i < 400 && waitpid(s.sid, &status, WNOHANG) == 0; i++)
        usleep(20000);
    CHECK(!alive(s.sid));
    const pid_t sid = s.sid;
    s.sid = -1;
    CHECK(alive(s.stranger));
    // and the watcher itself is gone after its SIGKILL round, which comes
    // as soon as the others are gone, not after its 5 s (the server's stop()
    // waits for the whole session)
    bool empty = false;
    for (int i = 0; i < 400 && !(empty = session_members(sid, kTag).empty()); i++)
        usleep(20000);
    CHECK(empty);
    const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - closed);
    std::printf("watcher: the session gone %lld ms after the server\n", static_cast<long long>(took.count()));
    CHECK(took.count() < 3000);
    finish(s);
}

}  // namespace

int main()
{
    test_members();
    test_stop();
    test_watcher();
    return test_result();
}
