// SPDX-License-Identifier: GPL-3.0-or-later
// Capture -> encode pipeline for one RDP connection.
//
// Owns flow control: a compositor frame is encoded only while FlowControl
// allows another frame in flight. A frame that arrives while the limit is
// reached is copied (inside VRAM) into a holding texture and encoded as soon
// as an acknowledgement frees a slot, so the last picture is never lost and
// nothing older than the newest picture is ever encoded.
//
// Every band of a frame is encoded by its own encoder; the frame is
// delivered once all bands are done.
#pragma once

#include <cstdlib>

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <vector>

#include "capture/egl_context.h"
#include "capture/pipewire_stream.h"
#include "encode/encoder.h"
#include "pipeline/avc444_motion.h"
#include "pipeline/cadence.h"
#include "pipeline/band_layout.h"
#include "pipeline/flow_control.h"
#include "pipeline/frame_pacer.h"
#include "pipeline/qoe_stats.h"

namespace urdp {

// The GFX frame id of the auxiliary views of a split AVC444 frame: its own
// frame, not in the flow control (acknowledged, but not waited for)
constexpr uint32_t kAuxFrameBit = 0x80000000u;

struct EncodedFrame
{
    uint32_t frame_id = 0;
    // AVC444 split: the auxiliary views of frame_id (sent as their own GFX
    // frame, kAuxFrameBit set in its id), the bands' Part::Aux pictures
    bool aux = false;
    std::vector<EncodedPicture> bands;  // indexed by band
};

// Any thread: the latest captured frame of every running pipeline is
// written to $URDP_DUMP_DIR (or /tmp) as urdp-frame-N.ppm, also when the
// desktop is still and no new frame comes. Debugging aid, bound to SIGUSR1.
void request_frame_dump();

class Pipeline
{
public:
    struct Config
    {
        std::string render_node = "/dev/dri/renderD128";
        uint32_t node = 0;
        int width = 0;
        int height = 0;
        int max_fps = 144;  // frames sent at most, and the virtual monitor's refresh rate
        bool virtual_monitor = false;  // see PipeWireStream::Config
        bool lift_rate_limit = true;   // see PipeWireStream::Config
        uint64_t settle_ns = 4'000'000;  // see PipeWireStream::Config
        int bands = 0;  // 0: default_bands() of the encoders
        EncoderConfig encoder;  // width/height/band are filled per band
    };

    struct Handlers
    {
        // Band layout of the stream; called before the first frame and on
        // every size change. The receiver (re)creates its surfaces.
        std::function<void(int width, int height, const std::vector<Band>& bands)> on_layout;
        // A complete frame is ready; called from an encoder thread.
        std::function<void()> on_frame_ready;
        // Pointer metadata; called from the capture thread.
        std::function<void(const CursorMeta&)> on_cursor;
        std::function<void()> on_error;
    };

    Pipeline();
    ~Pipeline();

    bool start(const Config& cfg, Handlers handlers);
    void stop();

    // Takes the oldest complete frame. Any thread.
    bool pop_frame(EncodedFrame* out);
    // The client acknowledged frame_id. Any thread.
    void on_ack(uint32_t frame_id);
    void set_acks_suspended(bool suspended);
    // The client asks for frames shift_ns later (< 0: earlier), to have
    // them come just before its refreshes (rdp/vsync_channel.h): the
    // sending grid moves by half of it, at most a quarter period. Any thread.
    void shift_phase(int64_t shift_ns);
    // The client's QoE frame acknowledgement ([MS-RDPEGFX] 2.2.2.21), for
    // the stats. Any thread.
    void on_qoe(uint32_t frame_id, uint32_t timestamp_ms, uint16_t start_end_ms, uint16_t end_screen_ms);
    // Next frame is encoded as IDR and sent even if nothing changed.
    void request_refresh();
    // Output on/off (client minimized, or no GFX channel yet).
    void set_output_enabled(bool enabled);
    // The client takes AVC444: with an AVC444 encoder config the auxiliary
    // view is encoded too from the next frame on. Any thread.
    void set_avc444(bool on) { avc444_ = on; }
    // Any thread: asks for another desktop size (virtual monitor);
    // on_layout follows once the stream has it.
    void resize(int width, int height) { stream_.resize(width, height); }
    // Any thread: see request_frame_dump().
    void dump_frame();

    const FlowControl& flow() const { return flow_; }

private:
    void on_format(int width, int height);
    void on_frame(const PipeWireStream::Frame& f);
    // SRC: the compositor buffer the picture came from (trace)
    void submit(GLuint tex, uint64_t pts_ns, GLuint src);
    void hold(GLuint tex, uint64_t pts_ns);
    // sends the held frame if flow control and the pacer let it, else
    // comes back when the pacer would; PipeWire thread
    void submit_held();
    // AVC444: the colour detail of the last frame, which went without it
    // (Avc444Motion), unless a frame came since (submits_ moved on)
    void refine(uint64_t submits);
    void trace_frame(const PipeWireStream::Frame& f, uint64_t now);
    bool trace_white_ = false;
    void on_picture(EncodedPicture&& pic);
    void destroy_gl();
    bool make_encoders();
    void retry_encoders();
    int encoder_retry_ms_ = 0;  // PipeWire thread
    uint32_t new_frame(uint64_t now, bool* keyframe);
    void drop_frames_locked(uint32_t from);
    void drop_frame(uint32_t frame_id);
    void encode_failed(uint32_t frame_id);
    bool count_failure();
    void copy_failed(GLuint tex, uint64_t pts_ns, GLuint src, bool encoder);
    void resend(bool new_encoders);
    bool no_hardware_ = false;  // encoders made without NVENC and MPP until the size changes; PipeWire thread
    void log_stats(uint64_t now);

    Config cfg_;
    Handlers h_;
    EglContext egl_;
    PipeWireStream stream_;
    FlowControl flow_;
    FramePacer pacer_{144};  // the --fps ceiling; PipeWire thread

    // GL thread state
    std::vector<Band> bands_;
    std::vector<std::unique_ptr<Encoder>> encoders_;
    GLuint read_fbo_ = 0;
    GLuint hold_tex_ = 0;
    GLuint hold_fbo_ = 0;
    int width_ = 0;
    int height_ = 0;
    bool held_ = false;
    uint64_t held_pts_ = 0;
    GLuint held_src_ = 0;
    uint64_t sent_pts_ = 0;  // the last frame sent's
    // URDP_TRACE_FRAMES=1: a line per frame captured and sent
    bool trace_frames_ = std::getenv("URDP_TRACE_FRAMES") && *std::getenv("URDP_TRACE_FRAMES") == '1';

    std::atomic<bool> keyframe_{true};
    std::atomic<bool> output_enabled_{false};
    std::atomic<bool> avc444_{false};
    Avc444Motion motion_;  // PipeWire thread
    // how even the frames are: from the compositor (their timestamps) and
    // into the encoders; under mx_ (log_stats() runs on any thread)
    Cadence cadence_in_, cadence_out_;
    // how old each frame sent was (drawn to copied: its error against an
    // even motion), and how late the pacer's timer ran; under mx_
    std::vector<uint64_t> sent_age_, timer_late_, arrival_after_due_;
    size_t sent_on_arrival_ = 0;
    uint64_t held_due_ns_ = 0;  // when submit_held() was asked for
    size_t phase_shifts_ = 0;    // under mx_: shift_phase() since the last stats
    int64_t phase_moved_ns_ = 0;
    // what the stream's one timer (call_at) is set for; the PipeWire thread's
    enum class Timer { None, Held, Refine, Encoders };
    Timer timer_ = Timer::None;
    void arm_held(uint64_t due_ns);
    bool encoders_avc444_ = false;  // PipeWire thread: the encoders make AVC444 views
    // the main views' size of the last complete frame (Avc444Motion)
    std::atomic<size_t> last_main_bytes_{Avc444Motion::kUnknown};
    uint64_t submits_ = 0;  // PipeWire thread
    std::vector<uint64_t> ack_rtts_;  // under mx_, per stats period
    std::vector<uint64_t> net_rtts_;  // the same from sending (FlowControl::on_sent)
    uint64_t unknown_acks_ = 0;
    QoeStats qoe_;  // under mx_

    struct Partial
    {
        EncodedFrame frame;
        size_t done = 0;
    };
    std::mutex mx_;
    // by frame id * 2 (+1: the auxiliary views of an AVC444 split frame)
    std::map<uint64_t, Partial> partial_;
    std::map<uint64_t, EncodedFrame> ready_;
    size_t band_count_ = 0;
    std::set<uint32_t> dropped_;  // frames an encoder failed: their other bands' pictures dropped
    int encode_failures_ = 0;  // frames failed in a row
    uint32_t last_id_ = 0;     // the newest frame given to the encoders
    // the newest one when a frame failed last: only a later one that
    // completes ends the row
    uint32_t failed_at_ = 0;
    uint32_t encoders_from_ = 0;  // frames up to this one went to earlier encoders

    // stats, under mx_
    struct Stat
    {
        uint64_t encode_ns;
        uint64_t latency_ns;
        size_t bytes;
        size_t main_bytes;  // the main views (not IDRs): what changed (Avc444Motion)
        bool aux;  // the colour detail alone (AVC444 split, refine): bytes only
    };
    std::vector<Stat> stats_;
    uint64_t stats_start_ = 0;
    uint64_t frames_in_ = 0;
    uint64_t frames_held_ = 0;
    // frames that came while the pipe was full (flow control), the frame
    // interval asked (the pacer's), and whether that rate is kept
    uint64_t frames_waited_ = 0;
    uint64_t asked_interval_ns_ = 0;
    RateWatch rate_watch_;
    // AVC444 frames sent with both views, without the colour detail, and
    // the colour detail alone after them
    uint64_t frames_full_ = 0, frames_plain_ = 0, frames_refine_ = 0;
    size_t still_bytes_ = 0;
};

}  // namespace urdp
