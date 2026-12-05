// SPDX-License-Identifier: GPL-3.0-or-later
// util/rt_priority against the host's rtkit: a thread gets SCHED_RR (with
// RLIMIT_RTTIME lowered as rtkit demands) or a lower nice level. Skips
// (77) without a system bus or rtkit. A request refused for rtkit's burst
// limit is asked again once the burst is over.
#include <pthread.h>
#include <sched.h>
#include <sys/resource.h>

#include <chrono>
#include <cstdio>
#include <string>
#include <thread>

#include "check.h"
#include "util/rt_priority.h"

using namespace urdp;

namespace {

// rtkit refuses with EBUSY ("Device or resource busy") once the user's
// requests reach its burst limit (25 in 20 s by default; the user's sessions
// and the other tests ask too): waits the burst out and asks once more.
template <typename F>
bool rtkit(F request, std::string* err)
{
    if (request(err))
        return true;
    if (err->find("busy") == std::string::npos)
        return false;
    std::fprintf(stderr, "rtkit burst limit (%s), asking again in 21 s\n", err->c_str());
    std::this_thread::sleep_for(std::chrono::seconds(21));
    err->clear();
    return request(err);
}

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
        CHECK(rtkit([&](std::string* e) { return make_thread_realtime(tid, 5, e); }, &err));
        if (!err.empty())
            std::fprintf(stderr, "%s\n", err.c_str());
        CHECK(policy_of(tid) == SCHED_RR);
        sched_param p{};
        CHECK(sched_getparam(tid, &p) == 0 && p.sched_priority == 5);
        // what rtkit demands of the process
        rlimit rl{};
        CHECK(getrlimit(RLIMIT_RTTIME, &rl) == 0 && rl.rlim_max != RLIM_INFINITY && rl.rlim_max <= 200000);
        // more than rtkit allows: clamped, still granted
        CHECK(rtkit([&](std::string* e) { return make_thread_realtime(tid, 99, e); }, &err));
        CHECK(sched_getparam(tid, &p) == 0 && p.sched_priority >= 1 && p.sched_priority <= 20);
    });
    t.join();
}

void test_high_priority()
{
    std::thread t([] {
        const pid_t tid = current_tid();
        std::string err;
        CHECK(rtkit([&](std::string* e) { return make_thread_high_priority(tid, -11, e); }, &err));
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
    const pid_t tid = current_tid();
    if (!rtkit([&](std::string* e) { return make_thread_high_priority(tid, 0, e); }, &err)) {
        std::printf("SKIP: %s\n", err.c_str());
        return 77;
    }
    test_realtime();
    test_high_priority();
    return test_result();
}
