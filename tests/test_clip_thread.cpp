// SPDX-License-Identifier: GPL-3.0-or-later
// clip/clip_thread: events from many threads run in order of posting, on
// the bridge's own thread; the bridge's timeouts run without events; a full
// queue refuses; the destructor runs what is queued and fails the pastes
// still waiting. Also clip_cache_cleanup.
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cstdlib>
#include <fstream>
#include <mutex>
#include <thread>
#include <vector>

#include "check.h"
#include "clip/clip_thread.h"

using namespace urdp;

namespace {

struct Desk : ClipDesktop
{
    std::mutex mu;
    std::vector<uint32_t> completed;
    std::vector<std::thread::id> threads;
    void offer(const std::vector<std::string>&) override
    {
        std::lock_guard lk(mu);
        threads.push_back(std::this_thread::get_id());
    }
    std::optional<Bytes> read(const std::string&, size_t) override { return std::nullopt; }
    int accept(uint32_t serial) override { return static_cast<int>(serial); }
    void complete(uint32_t serial, int, const std::optional<Bytes>& d) override
    {
        std::lock_guard lk(mu);
        CHECK(!d);
        completed.push_back(serial);
    }
};

struct Wire : ClipWire
{
    std::mutex mu;
    std::vector<uint32_t> requests;
    void format_list(const std::vector<ClipFormat>&) override {}
    void format_list_response(bool) override {}
    void data_request(uint32_t id) override
    {
        std::lock_guard lk(mu);
        requests.push_back(id);
    }
    void data_response(const std::optional<Bytes>&) override {}
    void file_contents_request(const FileContentsRequest&) override {}
    void file_contents_response(uint32_t, const std::optional<Bytes>&) override {}
};

template <typename F>
bool eventually(F f, int ms = 5000)
{
    for (int i = 0; i < ms; i++) {
        if (f())
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return f();
}

void test_order_and_thread()
{
    Desk desk;
    Wire wire;
    std::vector<int> seen;  // only touched on the bridge's thread
    std::thread::id bridge_thread;
    {
        ClipThread t(&desk, &wire, {});
        // fewer than the queue holds: posting never depends on the bridge's
        // thread keeping up (with 8000 it fell behind on a loaded host and
        // events were dropped by the cap, which test_full_queue checks)
        constexpr int kThreads = 4, kEach = 1000;
        static_assert(kThreads * kEach < ClipThread::kMaxEvents);
        std::vector<std::thread> ts;
        std::mutex order_mu;
        std::vector<int> posted;
        for (int k = 0; k < kThreads; k++)
            ts.emplace_back([&, k] {
                for (int i = 0; i < kEach; i++) {
                    // posting and recording under one lock: the order of posting
                    std::lock_guard lk(order_mu);
                    const int v = k * kEach + i;
                    CHECK(t.post([&seen, &bridge_thread, v](ClipBridge&) {
                        seen.push_back(v);
                        bridge_thread = std::this_thread::get_id();
                    }));
                    posted.push_back(v);
                }
            });
        for (auto& th : ts)
            th.join();
        t.post([](ClipBridge& b) { b.client_formats({{13, ""}}); });  // offers: on the bridge's thread
        CHECK_EQ(posted.size(), 4000u);
        // the destructor runs everything still queued
    }
    CHECK_EQ(seen.size(), 4000u);
    for (size_t i = 1; i < seen.size(); i++)
        if (seen[i - 1] / 1000 == seen[i] / 1000)
            CHECK(seen[i - 1] < seen[i]);  // in order per thread
    CHECK(bridge_thread != std::this_thread::get_id());
    CHECK(desk.threads.size() == 1 && desk.threads[0] == bridge_thread);
}

void test_ticks_and_teardown()
{
    Desk desk;
    Wire wire;
    std::atomic<uint64_t> clock{0};
    ClipBridge::Config c;
    c.now_ms = [&clock] { return clock.load(); };
    {
        ClipThread t(&desk, &wire, c);
        t.post([](ClipBridge& b) {
            b.client_formats({{13, ""}, {0xC100, "HTML Format"}});
            b.desktop_transfer("text/plain", 1);
        });
        CHECK(eventually([&] {
            std::lock_guard lk(wire.mu);
            return wire.requests.size() == 1;
        }));
        // no answer: the timeout comes from the tick, with no event
        clock = 15'000;
        CHECK(eventually([&] {
            std::lock_guard lk(desk.mu);
            return desk.completed == std::vector<uint32_t>{1};
        }, 3000));
        // a paste waiting when the thread ends: failed by the destructor
        t.post([](ClipBridge& b) { b.desktop_transfer("text/html", 2); });
    }
    CHECK(desk.completed == (std::vector<uint32_t>{1, 2}));
}

void test_full_queue()
{
    Desk desk;
    Wire wire;
    std::atomic<bool> go{false};
    ClipThread t(&desk, &wire, {});
    // the thread held in the first event
    CHECK(t.post([&go](ClipBridge&) {
        while (!go)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }));
    int accepted = 0;
    for (size_t i = 0; i < ClipThread::kMaxEvents + 10; i++)
        accepted += t.post([](ClipBridge&) {}) ? 1 : 0;
    CHECK(accepted >= static_cast<int>(ClipThread::kMaxEvents) - 1 && accepted <= static_cast<int>(ClipThread::kMaxEvents));
    // by bytes too
    CHECK(!t.post([](ClipBridge&) {}, ClipThread::kMaxQueuedBytes + 1));
    go = true;
    CHECK(eventually([&] { return t.post([](ClipBridge&) {}, ClipThread::kMaxQueuedBytes); }));
}

void test_cache_cleanup()
{
    char tmpl[] = "clip_thread_test.XXXXXX";
    const std::string dir = mkdtemp(tmpl);
    // a pid that is gone: a child that has exited and been reaped
    const pid_t child = fork();
    if (child == 0)
        _exit(0);
    waitpid(child, nullptr, 0);
    const std::string dead = dir + "/" + std::to_string(child) + "-3";
    const std::string alive = dir + "/" + std::to_string(getpid()) + "-1";
    mkdir(dead.c_str(), 0700);
    mkdir((dead + "/sub").c_str(), 0700);
    std::ofstream(dead + "/sub/f") << "x";
    mkdir(alive.c_str(), 0700);
    for (const char* other : {"/notours", "/12x-1", "/-1", "/123-", "/123-4a"})
        mkdir((dir + other).c_str(), 0700);
    CHECK_EQ(clip_cache_cleanup(dir), 1);
    struct stat st{};
    CHECK(stat(dead.c_str(), &st) != 0);
    CHECK(stat(alive.c_str(), &st) == 0);
    CHECK(stat((dir + "/notours").c_str(), &st) == 0);
    CHECK(stat((dir + "/123-4a").c_str(), &st) == 0);
    CHECK_EQ(clip_cache_cleanup(dir + "/missing"), 0);
    (void)!std::system(("rm -rf '" + dir + "'").c_str());
}

}  // namespace

int main()
{
    test_order_and_thread();
    test_ticks_and_teardown();
    test_full_queue();
    test_cache_cleanup();
    return test_result();
}
