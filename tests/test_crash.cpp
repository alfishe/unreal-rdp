// SPDX-License-Identifier: GPL-3.0-or-later
// util/crash: a fatal signal in any thread leaves one report on stderr (the
// signal, the thread's name, the address, a backtrace) and the process still
// dies of that signal. Each case runs in a child process.
#include <pthread.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

#include "check.h"
#include "util/crash.h"

using namespace urdp;

namespace {

struct Outcome
{
    int signal = 0;  // that killed the child, 0 if it exited
    std::string err;
};

template <typename F>
Outcome in_child(F body)
{
    int p[2];
    CHECK(pipe(p) == 0);
    const pid_t pid = fork();
    if (pid == 0) {
        close(p[0]);
        dup2(p[1], STDERR_FILENO);
        const rlimit no_core{0, 0};  // no core files from these
        setrlimit(RLIMIT_CORE, &no_core);
        install_crash_handler();
        body();
        _exit(0);
    }
    close(p[1]);
    Outcome o;
    char buf[4096];
    ssize_t n;
    while ((n = read(p[0], buf, sizeof buf)) > 0)
        o.err.append(buf, static_cast<size_t>(n));
    close(p[0]);
    int status = 0;
    waitpid(pid, &status, 0);
    if (WIFSIGNALED(status))
        o.signal = WTERMSIG(status);
    return o;
}

bool has(const std::string& s, const std::string& what)
{
    if (s.find(what) != std::string::npos)
        return true;
    std::fprintf(stderr, "not in the report: \"%s\"; the report:\n%s\n", what.c_str(), s.c_str());
    return false;
}

// What the capture thread did: a call through a pointer to garbage.
volatile int g_after = 0;
__attribute__((noinline)) void call_garbage()
{
    static volatile uintptr_t where = 0x40;
    auto fn = reinterpret_cast<void (*)()>(where);
    fn();
    g_after = 1;  // not a tail call: the return address is in here
}

void test_garbage_call_in_a_named_thread()
{
    const Outcome o = in_child([] {
        std::thread t([] {
            pthread_setname_np(pthread_self(), "urdp-capture");
            call_garbage();
        });
        t.join();
    });
    CHECK_EQ(o.signal, SIGSEGV);
    CHECK(has(o.err, "FATAL: signal 11 (SEGV) in thread \"urdp-capture\""));
    // 0x40, or 0x38 where UBSan's function check reads before it
    CHECK(has(o.err, ", address 0x"));
    if (o.err.find("pc is not code") != std::string::npos) {
        // the unwinder cannot start there (libgcc's faults): the caller
        // and the stack instead, and the report is complete
        // the caller is call_garbage(), in this program
        const size_t at = o.err.find("return address (the caller): ");
        CHECK(at != std::string::npos &&
              o.err.substr(at, o.err.find('\n', at) - at).find("test_crash(") != std::string::npos);
        CHECK(has(o.err, "end of stack scan\n"));
    } else {
        // UBSan's function check faults before the jump, in our code
        CHECK(has(o.err, "end of backtrace\n"));
    }
    CHECK(has(o.err, "test_crash("));  // code of ours
    // one report only
    CHECK(o.err.find("FATAL") == o.err.rfind("FATAL"));
}

void test_bad_read_has_a_backtrace()
{
    const Outcome o = in_child([] {
        std::thread t([] {
            pthread_setname_np(pthread_self(), "reader");
            static volatile int* volatile p = reinterpret_cast<int*>(0x10);
            (void)*p;
        });
        t.join();
    });
    CHECK_EQ(o.signal, SIGSEGV);
    CHECK(has(o.err, "in thread \"reader\""));
    CHECK(has(o.err, "address 0x10"));
    CHECK(has(o.err, "\nbacktrace:\n"));
    CHECK(has(o.err, "test_crash("));
    CHECK(has(o.err, "end of backtrace\n"));
    CHECK(o.err.find("pc is not code") == std::string::npos);
}

void test_abort()
{
    const Outcome o = in_child([] {
        pthread_setname_np(pthread_self(), "main-thread");
        abort();
    });
    CHECK_EQ(o.signal, SIGABRT);
    CHECK(has(o.err, "FATAL: signal 6 (ABRT) in thread \"main-thread\""));
    CHECK(o.err.find("address") == std::string::npos);
    CHECK(has(o.err, "end of backtrace\n"));
}

void test_stack_overflow_on_the_main_thread()
{
    const Outcome o = in_child([] {
        struct R
        {
            // deep enough for any stack; volatile keeps every frame
            static int down(int n)
            {
                volatile char pad[4096];
                pad[0] = static_cast<char>(n);
                if (n > (1 << 30))
                    return pad[0];
                return down(n + 1) + pad[0];
            }
        };
        R::down(0);
    });
    CHECK_EQ(o.signal, SIGSEGV);
    CHECK(has(o.err, "FATAL: signal 11 (SEGV)"));
}

void test_no_crash_no_report()
{
    const Outcome o = in_child([] {});
    CHECK_EQ(o.signal, 0);
    CHECK(o.err.find("FATAL") == std::string::npos);
}

}  // namespace

int main()
{
    test_garbage_call_in_a_named_thread();
    test_bad_read_has_a_backtrace();
    test_abort();
    test_stack_overflow_on_the_main_thread();
    test_no_crash_no_report();
    return test_result();
}
