// SPDX-License-Identifier: GPL-3.0-or-later
// The desktop's sound output: a virtual PipeWire sink ("Remote desktop")
// that applications of the session play to (PULSE_SINK / PIPEWIRE_NODE in
// their environment). What reaches it goes to the consumer - the active
// connection - with the time it was played (CLOCK_MONOTONIC); without a
// consumer it is dropped, as a sink with nothing behind it would.
//
// Fixed format: 48 kHz, stereo, signed 16 bit; PipeWire converts what the
// applications play.
//
// PipeWire restarting (an update, a crash, a configuration change) drops
// the connection; the sink then connects again every second under the same
// node name, so the session's applications find it again (PULSE_SINK).
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

#include <sys/types.h>

#include "audio/cycle_watch.h"

struct pw_thread_loop;
struct pw_context;
struct pw_core;
struct pw_stream;
struct spa_source;

namespace urdp {

class AudioSink
{
public:
    static constexpr uint32_t kRate = 48000;
    static constexpr uint32_t kChannels = 2;

    // samples interleaved, `frames` of them, the first played at first_ns
    using Consumer = std::function<void(const int16_t* samples, uint32_t frames, uint64_t first_ns)>;

    AudioSink();
    ~AudioSink();
    // node_name: PipeWire node.name, what PULSE_SINK names. quantum: frames
    // per graph cycle asked for (node.latency), smaller is less delay.
    bool start(const std::string& node_name, const std::string& description, uint32_t quantum);
    // before start(): the thread PipeWire runs on_process() on asks rtkit
    // for realtime (util/rt_priority.h) once it runs (default on)
    void set_realtime(bool on) { realtime_ = on; }
    void stop();
    // Replaces the consumer; the id clears it again, unless another has
    // been set since (a new connection took over).
    uint64_t set_consumer(Consumer c);
    void clear_consumer(uint64_t id);
    const std::string& node_name() const { return name_; }

    // times the sink came up on a connection to PipeWire (1 after start)
    uint64_t connections() const { return connections_.load(); }

    // PipeWire thread
    void on_process();
    void on_state(int old_state, int state, const char* error);
    void on_core_error(uint32_t id, int res, const char* message);
    void on_retry();

private:
    bool connect_locked(bool quiet = false);  // with the loop locked
    void disconnect_locked();
    void retry_soon();         // PipeWire thread

    std::string name_;
    std::string description_;
    uint32_t quantum_ = 0;
    spa_source* retry_ = nullptr;
    bool lost_ = false;        // PipeWire thread: waiting to reconnect
    bool came_up_ = false;     // this connection got to paused/streaming
    std::atomic<uint64_t> connections_{0};
    pw_thread_loop* loop_ = nullptr;
    pw_context* context_ = nullptr;
    pw_core* core_ = nullptr;
    pw_stream* stream_ = nullptr;
    struct Listener;
    std::unique_ptr<Listener> listener_;
    std::mutex mx_;
    Consumer consumer_;
    uint64_t consumer_id_ = 0;
    std::optional<CycleWatch> cycles_;  // PipeWire thread
    bool realtime_ = true;
    pid_t rt_tid_ = 0;  // PipeWire thread: the thread realtime was asked for
};

}  // namespace urdp
