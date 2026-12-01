// SPDX-License-Identifier: GPL-3.0-or-later
// LoopMailbox on a real PipeWire thread loop (no PipeWire daemon needed).
//
// Regression ("urdp-capture segfault", three times in a day): pw_loop_invoke
// has a single-writer queue, and PipeWire writes into it from its data loop
// without the thread loop's lock. Our posts from other threads, even under
// that lock, corrupted the queue and the loop called garbage. Here a thread
// queues on the loop as pw_stream's data loop does, all the time, while we
// post and call from several others; with pw_loop_invoke this crashed
// within a second.
//
// $URDP_STRESS_SECONDS (default 2) runs the random stress that long,
// $URDP_STRESS_SEED picks its seed (default: from the clock, printed).
#include <pipewire/pipewire.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <random>
#include <thread>
#include <vector>

#include "capture/loop_call.h"
#include "check.h"

using namespace urdp;

namespace {

// What pw_stream's data loop does: queue on the main loop from its own
// thread, without the thread loop's lock.
class ForeignWriter
{
public:
    explicit ForeignWriter(pw_thread_loop* loop) : loop_(loop), t_([this] { run(); }) {}
    ~ForeignWriter()
    {
        stop_ = true;
        t_.join();
        // what is queued refers to this
        while (ran_ != queued_)
            std::this_thread::yield();
    }
    long queued() const { return queued_; }
    long ran() const { return ran_; }

private:
    void run()
    {
        while (!stop_) {
            const int r = pw_loop_invoke(
                pw_thread_loop_get_loop(loop_),
                [](spa_loop*, bool, uint32_t, const void*, size_t, void* d) -> int {
                    static_cast<ForeignWriter*>(d)->ran_++;
                    return 0;
                },
                1, nullptr, 0, false, this);
            if (r >= 0)
                queued_++;
            // often, but not so often that the queue is always full
            std::this_thread::sleep_for(std::chrono::microseconds(r >= 0 ? 2 : 200));
        }
    }
    pw_thread_loop* loop_;
    std::atomic<bool> stop_{false};
    std::atomic<long> queued_{0};
    std::atomic<long> ran_{0};
    std::thread t_;
};

struct Loop
{
    pw_thread_loop* loop = pw_thread_loop_new("test-loop", nullptr);
    Loop() { CHECK(loop && pw_thread_loop_start(loop) == 0); }
    ~Loop()
    {
        pw_thread_loop_stop(loop);
        pw_thread_loop_destroy(loop);
    }
};

void test_post_and_call_beside_pipewire()
{
    Loop l;
    LoopMailbox mail;
    CHECK(mail.open(l.loop));
    constexpr int kThreads = 4;
    constexpr int kPosts = 100000;
    std::atomic<long> sum{0};
    std::vector<int> last(kThreads, -1);  // per thread: in the order posted
    std::atomic<int> out_of_order{0};
    std::atomic<long> calls{0};
    {
        ForeignWriter pipewire(l.loop);
        std::vector<std::thread> ts;
        for (int t = 0; t < kThreads; t++)
            ts.emplace_back([&, t] {
                for (int i = 0; i < kPosts; i++) {
                    mail.post([&, t, i] {
                        if (i != last[t] + 1)
                            out_of_order++;
                        last[t] = i;
                        sum += i + 1;
                    });
                    if (i % 1000 == 0)
                        CHECK(mail.call([&] { calls++; }));
                }
            });
        for (auto& t : ts)
            t.join();
        // everything posted has run once the loop answers a call
        bool on_loop = false;
        CHECK(mail.call([&] { on_loop = pw_thread_loop_in_thread(l.loop); }));
        CHECK(on_loop);
        CHECK(pipewire.queued() > 0);
    }
    CHECK(sum == static_cast<long>(kThreads) * kPosts * (kPosts + 1) / 2);
    CHECK(out_of_order == 0);
    CHECK(calls == kThreads * (kPosts / 1000));
    mail.close();
}

void test_on_the_loop_thread()
{
    Loop l;
    LoopMailbox mail;
    CHECK(mail.open(l.loop));
    // from the loop's own thread: run at once, nested calls too
    std::vector<int> order;
    CHECK(mail.call([&] {
        order.push_back(1);
        CHECK(mail.call([&] { order.push_back(2); }));
        mail.post([&] { order.push_back(3); });
        order.push_back(4);
    }));
    CHECK(order == (std::vector<int>{1, 2, 3, 4}));
    // closed from the loop's thread itself
    CHECK(mail.call([&] { mail.close(); }));
    bool ran = false;
    mail.post([&] { ran = true; });
    CHECK(!mail.call([&] { ran = true; }));
    CHECK(!ran);
    // open again
    CHECK(mail.open(l.loop));
    CHECK(mail.call([&] { ran = true; }));
    CHECK(ran);
}

void test_not_open()
{
    LoopMailbox mail;
    bool ran = false;
    mail.post([&] { ran = true; });
    CHECK(!mail.call([&] { ran = true; }));
    CHECK(!ran);
    CHECK(!mail.open(nullptr));
    mail.close();
    mail.close();
}

// A latch the loop thread waits on, so that work piles up behind it.
struct Gate
{
    std::atomic<bool> open{false};
    std::atomic<bool> entered{false};
    void wait()
    {
        entered = true;
        while (!open)
            std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
    void until_entered() const
    {
        while (!entered)
            std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
};

void test_close_drops_what_waits()
{
    Loop l;
    LoopMailbox mail;
    CHECK(mail.open(l.loop));
    Gate gate;
    mail.post([&] { gate.wait(); });
    gate.until_entered();
    // queued behind the gate: a call and posts holding resources
    auto token = std::make_shared<int>(0);
    std::atomic<bool> call_ran{false};
    std::atomic<int> call_result{-1};
    std::thread caller([&] { call_result = mail.call([&] { call_ran = true; }) ? 1 : 0; });
    for (int i = 0; i < 100; i++)
        mail.post([token] { ++*token; });
    CHECK(token.use_count() == 101);
    CHECK(mail.delivered() == 0);  // the gate is still shut
    // close() drops the queue at once (the waiting caller returns false),
    // then waits for the loop to finish what it runs
    std::thread closer([&] { mail.close(); });
    while (call_result == -1)
        std::this_thread::sleep_for(std::chrono::microseconds(100));
    CHECK(call_result == 0);
    gate.open = true;
    closer.join();
    caller.join();
    CHECK(!call_ran);
    CHECK(*token == 0);
    CHECK(token.use_count() == 1);  // the dropped posts are freed
}

void test_close_waits_for_a_running_call()
{
    Loop l;
    LoopMailbox mail;
    CHECK(mail.open(l.loop));
    Gate gate;
    std::atomic<int> call_result{-1};
    std::atomic<bool> finished{false};
    std::thread caller([&] {
        call_result = mail.call([&] {
            gate.wait();
            finished = true;
        }) ? 1 : 0;
    });
    gate.until_entered();
    std::thread closer([&] { mail.close(); });
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK(call_result == -1);  // running: the caller waits for it
    gate.open = true;
    caller.join();
    closer.join();
    CHECK(call_result == 1);
    CHECK(finished);
}

// Random operations from several threads beside PipeWire's own writer,
// with open/close cycles. Every function is run at most once, the ones
// posted while open and not dropped exactly once, and all are freed
// (counted by a token's destructor).
void test_random_stress()
{
    const char* secs_env = std::getenv("URDP_STRESS_SECONDS");
    const double seconds = secs_env ? std::atof(secs_env) : 2.0;
    const char* seed_env = std::getenv("URDP_STRESS_SEED");
    const unsigned seed = seed_env ? static_cast<unsigned>(std::strtoul(seed_env, nullptr, 10))
                                   : static_cast<unsigned>(std::chrono::steady_clock::now().time_since_epoch().count());
    std::printf("random stress: seed %u, %.1f s\n", seed, seconds);

    struct Counter
    {
        std::atomic<long> made{0}, freed{0}, ran{0};
    } c;
    struct Token
    {
        Counter* c;
        std::atomic<int> runs{0};
        explicit Token(Counter* c) : c(c) { c->made++; }
        ~Token() { c->freed++; }
    };
    std::atomic<int> double_runs{0};

    Loop l;
    LoopMailbox mail;
    CHECK(mail.open(l.loop));
    ForeignWriter pipewire(l.loop);
    const auto end = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
    std::vector<std::thread> ts;
    for (int t = 0; t < 4; t++)
        ts.emplace_back([&, t] {
            std::mt19937 rng(seed + static_cast<unsigned>(t));
            while (std::chrono::steady_clock::now() < end) {
                const unsigned op = rng() % 100;
                auto tok = std::make_shared<Token>(&c);
                auto body = [&, tok] {
                    if (tok->runs++ != 0)
                        double_runs++;
                    c.ran++;
                };
                if (op < 70) {
                    mail.post(body);
                } else if (op < 95) {
                    mail.call(body);
                } else if (op < 98 && t == 0) {
                    mail.close();  // others keep going: posts dropped, calls false
                    std::this_thread::sleep_for(std::chrono::microseconds(rng() % 200));
                    CHECK(mail.open(l.loop));
                } else {
                    // from the loop's thread
                    mail.post([&, body] { mail.post(body); });
                }
            }
        });
    for (auto& t : ts)
        t.join();
    mail.call([] {});
    mail.close();
    CHECK(double_runs == 0);
    CHECK(c.made == c.freed);
    CHECK(c.ran <= c.made);
    CHECK(c.ran > 0);
    CHECK(pipewire.queued() > 0);
}

}  // namespace

int main()
{
    setenv("PIPEWIRE_DEBUG", "1", 0);  // errors only: a full queue warns per call
    pw_init(nullptr, nullptr);
    test_not_open();
    test_post_and_call_beside_pipewire();
    test_on_the_loop_thread();
    test_close_drops_what_waits();
    test_close_waits_for_a_running_call();
    test_random_stress();
    pw_deinit();
    return test_result();
}
