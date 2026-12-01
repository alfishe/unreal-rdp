// SPDX-License-Identifier: GPL-3.0-or-later
// util/rt_priority against the host's rtkit: a thread gets SCHED_RR (with
// RLIMIT_RTTIME lowered as rtkit demands) or a lower nice level. Skips
// (77) without a system bus or rtkit.
#include <pthread.h>
#include <sched.h>
#include <sys/resource.h>

#include <cstdio>
#include <string>
#include <thread>

#include "check.h"
#include "util/rt_priority.h"

using namespace urdp;

namespace {

int policy_of(pid_t tid)
{
    return sched_getscheduler(tid) & ~SCHED_RESET_ON_FORK;
}

void test_realtime()
{
    std::thread t([] {
        const pid_t tid = current_tid();
        CHECK(policy_of(tid) == SCHED_OTHER);
        std::string err;
        CHECK(make_thread_realtime(tid, 5, &err));
        if (!err.empty())
            std::fprintf(stderr, "%s\n", err.c_str());
        CHECK(policy_of(tid) == SCHED_RR);
        sched_param p{};
        CHECK(sched_getparam(tid, &p) == 0 && p.sched_priority == 5);
        // what rtkit demands of the process
        rlimit rl{};
        CHECK(getrlimit(RLIMIT_RTTIME, &rl) == 0 && rl.rlim_max != RLIM_INFINITY && rl.rlim_max <= 200000);
        // more than rtkit allows: clamped, still granted
        CHECK(make_thread_realtime(tid, 99, &err));
        CHECK(sched_getparam(tid, &p) == 0 && p.sched_priority >= 1 && p.sched_priority <= 20);
    });
    t.join();
}

void test_high_priority()
{
    std::thread t([] {
        const pid_t tid = current_tid();
        std::string err;
        CHECK(make_thread_high_priority(tid, -11, &err));
        if (!err.empty())
            std::fprintf(stderr, "%s\n", err.c_str());
        CHECK(policy_of(tid) == SCHED_OTHER);
        CHECK(getpriority(PRIO_PROCESS, static_cast<id_t>(tid)) == -11);
        // the other threads keep theirs
        CHECK(getpriority(PRIO_PROCESS, static_cast<id_t>(getpid())) == 0);
    });
    t.join();
}

}  // namespace

int main()
{
    std::string err;
    if (!make_thread_high_priority(current_tid(), 0, &err)) {
        std::printf("SKIP: %s\n", err.c_str());
        return 77;
    }
    test_realtime();
    test_high_priority();
    return test_result();
}
