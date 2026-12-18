// SPDX-License-Identifier: GPL-3.0-or-later
// Consumes a compositor ScreenCast node as DMA-BUF frames.
//
// Runs its own PipeWire thread loop. The GL context is current on that
// thread inside every callback, so the frame handler can copy straight out
// of the compositor buffer. Only the newest queued frame is handed out.
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <map>

#include "capture/deadline_timer.h"
#include "capture/egl_context.h"
#include "capture/loop_call.h"
#include "capture/rate_lift.h"
#include "capture/settle_queue.h"
#include "rdp/pointer.h"

struct pw_thread_loop;
struct pw_context;
struct pw_core;
struct pw_stream;
struct pw_buffer;
struct spa_pod;
struct spa_pod_builder;
struct spa_source;

namespace urdp {

class PipeWireStream
{
public:
    struct Frame
    {
        GLuint tex = 0;       // compositor buffer wrapped as a texture
        int width = 0;
        int height = 0;
        uint64_t pts_ns = 0;  // compositor timestamp, CLOCK_MONOTONIC, 0 if unknown
    };

    struct Handlers
    {
        // Size known or changed; no frame of the old size follows.
        std::function<void(int width, int height)> on_format;
        std::function<void(const Frame&)> on_frame;
        // Pointer metadata (cursor mode "metadata"), in stream order and
        // also from buffers that carry no new picture.
        std::function<void(const CursorMeta&)> on_cursor;
        std::function<void()> on_error;
    };

    struct Config
    {
        uint32_t node = 0;
        int width = 0;   // virtual monitors take this size
        int height = 0;
        int max_fps = 144;
        // Virtual monitors: the producer's default is 60, and its refresh
        // rate follows the negotiated maximum, so refuse anything lower.
        // A real monitor offers its own refresh rate; leave this off there.
        bool require_max_fps = false;
        // With require_max_fps: lift mutter's frame rate limit once the
        // monitor has its refresh rate (see capture/rate_lift.h).
        bool lift_rate_limit = true;
        // Time a buffer gets after the compositor stamped it before it is
        // read, when the driver puts no fences on it to wait for (see
        // capture/dmabuf_sync.h). 0 reads at once.
        uint64_t settle_ns = 4'000'000;
    };

    PipeWireStream();
    ~PipeWireStream();
    PipeWireStream(const PipeWireStream&) = delete;
    PipeWireStream& operator=(const PipeWireStream&) = delete;

    bool start(const Config& cfg, EglContext* egl, Handlers handlers);
    void stop();
    // Runs fn on the PipeWire thread with the GL context current and waits.
    void invoke(const std::function<void()>& fn);
    // Same without waiting.
    void post(std::function<void()> fn);
    // Any thread: asks the producer for another size. A virtual monitor
    // takes it; on_format follows once the new format is agreed on.
    void resize(int width, int height);
    // PipeWire thread: runs fn there at mono_ns (CLOCK_MONOTONIC), GL
    // context current. One at a time: a later call replaces a pending one.
    void call_at(uint64_t mono_ns, std::function<void()> fn);
    // PipeWire thread: the texture of the last frame delivered, while its
    // buffer is still imported; 0 otherwise.
    GLuint last_texture() const;

private:
    struct Imported
    {
        EGLImage image = EGL_NO_IMAGE_KHR;
        GLuint tex = 0;
    };

    friend struct PipeWireCallbacks;
    const ::spa_pod* build_format(::spa_pod_builder* b, const uint64_t* mods, size_t n,
                                       bool fixate) const;
    // offers the formats again (size, frame rate); PipeWire thread
    void renegotiate();
    void drop_imports();

    Config cfg_;
    EglContext* egl_ = nullptr;
    Handlers h_;
    pw_thread_loop* loop_ = nullptr;
    LoopMailbox mail_;  // invoke(), post() from other threads
    pw_context* context_ = nullptr;
    pw_core* core_ = nullptr;
    pw_stream* stream_ = nullptr;
    struct Listener;
    Listener* listener_ = nullptr;
    int width_ = 0;
    int height_ = 0;
    uint64_t modifier_ = 0;
    bool negotiated_ = false;
    RateLift rate_{0, false};
    // After a format change mutter draws a frame at once, often before the
    // new buffers are there, and nothing more while the desktop is still.
    // If no frame comes, pausing and resuming the stream makes it draw one.
    void frame_watch(bool arm);
    spa_source* frame_timer_ = nullptr;
    // call_at(): its own thread, posting to the loop (deadline_timer.h: why)
    DeadlineTimer deadline_{[](std::function<void()> fn) { fn(); }};
    uint64_t call_gen_ = 0;  // the loop's thread
    // buffers waiting for the compositor's drawing to finish (settle_queue.h)
    SettleQueue settle_;
    DeadlineTimer settle_timer_{[](std::function<void()> fn) { fn(); }};
    uint64_t settle_gen_ = 0;  // the loop's thread
    void settle(const SettleQueue::Actions& a);
    void use_buffer(pw_buffer* pwb);  // hands it on, gives it back
    int frame_retries_ = 0;
    // Test hook: $URDP_TEST_DROP_AFTER_FORMAT_MS drops the buffers that come
    // in that long after each format change, as if they came before the new
    // buffers (tests/integration/display_control.sh); with
    // $URDP_TEST_NO_FRAME_WATCH set there is no frame_watch() to recover.
    uint64_t drop_until_ns_ = 0;
    bool stopping_ = false;  // the loop thread's: no more GL work
    bool bad_cursor_logged_ = false;
    // buffers by DmaBufWait: idle, waited, timed out, unsupported
    std::array<uint64_t, 4> sync_counts_{};
    bool fences_seen_ = false;  // the driver fences its writes: no settling
    uint64_t settle_waits_ = 0;
    std::map<pw_buffer*, Imported> imported_;
    pw_buffer* last_buffer_ = nullptr;  // of the last frame delivered
};

}  // namespace urdp
