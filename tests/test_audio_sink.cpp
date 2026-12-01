// SPDX-License-Identifier: GPL-3.0-or-later
// AudioSink against a PipeWire daemon of its own (its own socket, so the
// user's sound is not touched): the sink comes up, the daemon is killed and
// started again, and the sink must connect again by itself, as it must
// after PipeWire restarts under a running server. Skips (77) without the
// pipewire binary.
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

#include "capture/audio_sink.h"
#include "session/runtime_files.h"
#include "check.h"

using namespace urdp;

namespace {

constexpr int kSkip = 77;

pid_t start_daemon(const std::string& core)
{
    const pid_t pid = fork();
    if (pid == 0) {
        setenv("PIPEWIRE_CORE", core.c_str(), 1);
        setenv("PIPEWIRE_DEBUG", "1", 1);
        execlp("pipewire", "pipewire", static_cast<char*>(nullptr));
        _exit(127);
    }
    return pid;
}

void stop_daemon(pid_t pid)
{
    kill(pid, SIGKILL);  // as a crash: no goodbye to the clients
    waitpid(pid, nullptr, 0);
}

bool wait_for(const AudioSink& s, uint64_t n, int seconds)
{
    for (int i = 0; i < seconds * 20; i++) {
        if (s.connections() >= n)
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return false;
}

}  // namespace

int main()
{
    if (std::system("command -v pipewire >/dev/null 2>&1") != 0 || !std::getenv("XDG_RUNTIME_DIR")) {
        std::printf("skipped: no pipewire binary or XDG_RUNTIME_DIR\n");
        return kSkip;
    }
    const std::string core = "urdp-test-sink-" + std::to_string(getpid());
    setenv("PIPEWIRE_REMOTE", core.c_str(), 1);
    pid_t d = start_daemon(core);
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    {
        AudioSink sink;
        CHECK(sink.start("urdp-test-sink", "test", 256));
        CHECK(wait_for(sink, 1, 5));
        // a crash of the daemon, then it comes back a little later
        stop_daemon(d);
        std::this_thread::sleep_for(std::chrono::milliseconds(1500));
        d = start_daemon(core);
        CHECK(wait_for(sink, 2, 10));
        // and once more, to see the retrying does not stop after one
        stop_daemon(d);
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        d = start_daemon(core);
        CHECK(wait_for(sink, 3, 10));
        std::printf("connections: %llu\n", static_cast<unsigned long long>(sink.connections()));
        sink.stop();
    }
    // stopped while the daemon is gone: no hang, no retry left behind
    {
        AudioSink sink;
        CHECK(sink.start("urdp-test-sink", "test", 256));
        CHECK(wait_for(sink, 1, 5));
        stop_daemon(d);
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        sink.stop();
    }
    // the daemon killed: its sockets are left (runtime_files.h)
    const std::string dir = std::getenv("XDG_RUNTIME_DIR");
    CHECK(urdp::remove_locked_socket(dir, core));
    CHECK(urdp::remove_locked_socket(dir, core + "-manager"));
    return test_result();
}
