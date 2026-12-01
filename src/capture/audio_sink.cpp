// SPDX-License-Identifier: GPL-3.0-or-later
#include "capture/audio_sink.h"

#include <cerrno>
#include <ctime>
#include <mutex>
#include <string>
#include <thread>

#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>

#include "audio/media_clock.h"
#include "util/log.h"
#include "util/rt_priority.h"

namespace urdp {

struct AudioSink::Listener
{
    spa_hook stream{};
    spa_hook core{};
};

namespace {

constexpr uint64_t kRetryNs = 1'000'000'000;

void on_process_cb(void* data) { static_cast<AudioSink*>(data)->on_process(); }

void on_state_cb(void* data, pw_stream_state old, pw_stream_state state, const char* error)
{
    static_cast<AudioSink*>(data)->on_state(old, state, error);
}

void on_core_error_cb(void* data, uint32_t id, int /*seq*/, int res, const char* message)
{
    static_cast<AudioSink*>(data)->on_core_error(id, res, message);
}

void on_retry_cb(void* data, uint64_t /*expirations*/) { static_cast<AudioSink*>(data)->on_retry(); }

const pw_stream_events kEvents = [] {
    pw_stream_events e{};
    e.version = PW_VERSION_STREAM_EVENTS;
    e.state_changed = on_state_cb;
    e.process = on_process_cb;
    return e;
}();

const pw_core_events kCoreEvents = [] {
    pw_core_events e{};
    e.version = PW_VERSION_CORE_EVENTS;
    e.error = on_core_error_cb;
    return e;
}();

}  // namespace

AudioSink::AudioSink() : listener_(std::make_unique<Listener>()) {}

AudioSink::~AudioSink() { stop(); }

bool AudioSink::start(const std::string& node_name, const std::string& description, uint32_t quantum)
{
    cycles_.emplace(quantum, kRate);  // before the stream runs: read on its thread only
    static std::once_flag pw_once;
    std::call_once(pw_once, [] { pw_init(nullptr, nullptr); });
    name_ = node_name;
    description_ = description;
    quantum_ = quantum;
    loop_ = pw_thread_loop_new("urdp-audio", nullptr);
    if (!loop_)
        return false;
    context_ = pw_context_new(pw_thread_loop_get_loop(loop_), nullptr, 0);
    if (!context_)
        return false;
    retry_ = pw_loop_add_timer(pw_thread_loop_get_loop(loop_), on_retry_cb, this);
    if (!retry_ || pw_thread_loop_start(loop_) < 0)
        return false;
    pw_thread_loop_lock(loop_);
    const bool ok = connect_locked();
    if (!ok)
        disconnect_locked();
    pw_thread_loop_unlock(loop_);
    if (ok)
        LOG_INFO("sound output %s (%u Hz, %u frames per cycle)", node_name.c_str(), kRate, quantum);
    return ok;
}

bool AudioSink::connect_locked(bool quiet)
{
    came_up_ = false;
    core_ = pw_context_connect(context_, nullptr, 0);
    if (!core_) {
        if (!quiet)
            LOG_ERR("sound output: cannot connect to PipeWire");
        return false;
    }
    pw_core_add_listener(core_, &listener_->core, &kCoreEvents, this);
    const std::string latency = std::to_string(quantum_) + "/" + std::to_string(kRate);
    stream_ = pw_stream_new(core_, "unreal-rdp sound",
                            pw_properties_new(PW_KEY_MEDIA_CLASS, "Audio/Sink", PW_KEY_NODE_NAME, name_.c_str(),
                                              PW_KEY_NODE_DESCRIPTION, description_.c_str(), PW_KEY_NODE_VIRTUAL,
                                              "true", PW_KEY_NODE_LATENCY, latency.c_str(), "audio.channels", "2",
                                              "audio.position", "FL,FR", nullptr));
    if (!stream_)
        return false;
    pw_stream_add_listener(stream_, &listener_->stream, &kEvents, this);
    uint8_t buf[1024];
    spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof(buf));
    spa_audio_info_raw info{};
    info.format = SPA_AUDIO_FORMAT_S16_LE;
    info.rate = kRate;
    info.channels = kChannels;
    info.position[0] = SPA_AUDIO_CHANNEL_FL;
    info.position[1] = SPA_AUDIO_CHANNEL_FR;
    const spa_pod* params[1] = {spa_format_audio_raw_build(&b, SPA_PARAM_EnumFormat, &info)};
    if (pw_stream_connect(stream_, PW_DIRECTION_INPUT, PW_ID_ANY,
                          static_cast<pw_stream_flags>(PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS |
                                                       PW_STREAM_FLAG_RT_PROCESS),
                          params, 1) < 0) {
        LOG_ERR("sound output: pw_stream_connect failed");
        return false;
    }
    return true;
}

void AudioSink::disconnect_locked()
{
    if (stream_) {
        spa_hook_remove(&listener_->stream);
        pw_stream_destroy(stream_);
        stream_ = nullptr;
    }
    if (core_) {
        spa_hook_remove(&listener_->core);
        pw_core_disconnect(core_);
        core_ = nullptr;
    }
    listener_->stream = spa_hook{};
    listener_->core = spa_hook{};
}

void AudioSink::on_state(int old_state, int state, const char* error)
{
    const auto st = static_cast<pw_stream_state>(state);
    if (st == PW_STREAM_STATE_ERROR)
        LOG_ERR("sound output: %s", error ? error : "error");
    else
        LOG_INFO("sound output: %s", pw_stream_state_as_string(st));
    if ((st == PW_STREAM_STATE_PAUSED || st == PW_STREAM_STATE_STREAMING) && !came_up_) {
        came_up_ = true;
        connections_++;
    }
    // the daemon went away (or refused the stream): connect again
    if (st == PW_STREAM_STATE_ERROR ||
        (st == PW_STREAM_STATE_UNCONNECTED && old_state != PW_STREAM_STATE_UNCONNECTED))
        retry_soon();
}

void AudioSink::on_core_error(uint32_t id, int res, const char* message)
{
    if (id != PW_ID_CORE)
        return;  // about an object, not the connection
    LOG_WARN("sound output: PipeWire connection: %s (%d)", message ? message : "error", res);
    if (res == -EPIPE)
        retry_soon();
}

void AudioSink::retry_soon()
{
    if (lost_ || !retry_)
        return;
    lost_ = true;
    LOG_WARN("sound output: lost PipeWire, connecting again every second");
    timespec t{0, 0};
    t.tv_nsec = static_cast<long>(kRetryNs / 10);  // the first try soon
    pw_loop_update_timer(pw_thread_loop_get_loop(loop_), retry_, &t, nullptr, false);
}

void AudioSink::on_retry()
{
    // on the loop's thread, which holds the loop's lock here
    disconnect_locked();
    if (connect_locked(true)) {
        lost_ = false;
        cycles_.emplace(quantum_, kRate);  // the new graph's cycles are told afresh
        LOG_INFO("sound output %s: connected again", name_.c_str());
        return;
    }
    disconnect_locked();
    timespec t{static_cast<time_t>(kRetryNs / 1'000'000'000), 0};
    pw_loop_update_timer(pw_thread_loop_get_loop(loop_), retry_, &t, nullptr, false);
}

void AudioSink::stop()
{
    if (!loop_)
        return;
    pw_thread_loop_lock(loop_);
    disconnect_locked();
    if (retry_) {
        pw_loop_destroy_source(pw_thread_loop_get_loop(loop_), retry_);
        retry_ = nullptr;
    }
    pw_thread_loop_unlock(loop_);
    pw_thread_loop_stop(loop_);
    if (context_) {
        pw_context_destroy(context_);
        context_ = nullptr;
    }
    pw_thread_loop_destroy(loop_);
    loop_ = nullptr;
}

uint64_t AudioSink::set_consumer(Consumer c)
{
    std::lock_guard lk(mx_);
    consumer_ = std::move(c);
    return ++consumer_id_;
}

void AudioSink::clear_consumer(uint64_t id)
{
    std::lock_guard lk(mx_);
    if (id == consumer_id_)
        consumer_ = nullptr;
}

void AudioSink::on_process()
{
    // realtime for the thread this runs on, asked once it is known (and
    // again if PipeWire moves it); the D-Bus call goes on a thread of its own
    if (realtime_) {
        const pid_t tid = current_tid();
        if (tid != rt_tid_) {
            rt_tid_ = tid;
            std::thread([tid] {
                std::string err;
                if (make_thread_realtime(tid, 20, &err))
                    LOG_INFO("sound: PipeWire thread %d realtime (rtkit)", static_cast<int>(tid));
                else
                    LOG_WARN("sound: PipeWire thread stays at normal priority: %s", err.c_str());
            }).detach();
        }
    }
    pw_buffer* b = pw_stream_dequeue_buffer(stream_);
    if (!b)
        return;
    spa_buffer* sb = b->buffer;
    if (sb->n_datas > 0 && sb->datas[0].data && sb->datas[0].chunk) {
        const spa_data& d = sb->datas[0];
        const uint32_t offset = std::min(d.chunk->offset, d.maxsize);
        const uint32_t size = std::min(d.chunk->size, d.maxsize - offset);
        const uint32_t frames = size / (kChannels * sizeof(int16_t));
        if (cycles_) {
            if (const auto m = cycles_->cycle(frames)) {
                if (cycles_->too_long())
                    LOG_WARN("%s", m->c_str());
                else
                    LOG_INFO("%s", m->c_str());
            }
        }
        // the graph cycle's time: when this block is played
        pw_time t{};
        uint64_t when = 0;
        if (pw_stream_get_time_n(stream_, &t, sizeof t) == 0 && t.now > 0)
            when = static_cast<uint64_t>(t.now);
        else
            when = monotonic_now_ns();
        std::lock_guard lk(mx_);
        if (consumer_ && frames)
            consumer_(reinterpret_cast<const int16_t*>(static_cast<const uint8_t*>(d.data) + offset), frames, when);
    }
    pw_stream_queue_buffer(stream_, b);
}

}  // namespace urdp
