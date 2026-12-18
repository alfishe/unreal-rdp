// SPDX-License-Identifier: GPL-3.0-or-later
#include "pipeline/pipeline.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "encode/encoder_factory.h"
#include "pipeline/gpu_wait.h"
#include "util/log.h"

namespace urdp {
namespace {

constexpr uint64_t kStatsPeriodNs = 5'000'000'000ULL;

// A test hook NAME=N[:COUNT]: true from the Nth call on, COUNT calls (all
// without it).
class TestFailure
{
public:
    explicit TestFailure(const char* name)
    {
        if (const char* v = std::getenv(name))
            std::sscanf(v, "%ld:%ld", &from_, &count_);
    }
    bool next()
    {
        if (from_ <= 0)
            return false;
        const long n = ++calls_;
        return n >= from_ && (count_ <= 0 || n < from_ + count_);
    }

private:
    long from_ = 0, count_ = 0;
    std::atomic<long> calls_{0};
};

// Tests: URDP_TEST_COPY_FAIL fails the copy of a frame's last band.
bool test_copy_fails()
{
    static TestFailure f("URDP_TEST_COPY_FAIL");
    return f.next();
}

// Tests: URDP_TEST_PICTURE_FAIL fails pictures an encoder of any kind took,
// on its thread.
bool test_picture_fails()
{
    static TestFailure f("URDP_TEST_PICTURE_FAIL");
    return f.next();
}

std::atomic<int> g_dump_seq{0};
// running pipelines, for request_frame_dump()
std::mutex g_live_mx;
std::set<Pipeline*> g_live;

// Writes the bound read framebuffer as a PPM file, for comparing what the
// compositor delivered with what a client shows.
void dump_read_framebuffer(int width, int height)
{
    std::vector<unsigned char> rgb(static_cast<size_t>(width) * height * 3);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, width, height, GL_RGB, GL_UNSIGNED_BYTE, rgb.data());
    const char* dir = std::getenv("URDP_DUMP_DIR");
    const std::string path = std::string(dir && *dir ? dir : "/tmp") + "/urdp-frame-" +
                             std::to_string(g_dump_seq++) + ".ppm";
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) {
        LOG_ERR("cannot write %s", path.c_str());
        return;
    }
    std::fprintf(f, "P6\n%d %d\n255\n", width, height);
    std::fwrite(rgb.data(), 1, rgb.size(), f);
    std::fclose(f);
    LOG_INFO("captured frame written to %s", path.c_str());
}

uint64_t percentile(std::vector<uint64_t>& v, int p)
{
    if (v.empty())
        return 0;
    std::sort(v.begin(), v.end());
    return v[std::min(v.size() - 1, v.size() * static_cast<size_t>(p) / 100)];
}

}  // namespace

void request_frame_dump()
{
    std::lock_guard lk(g_live_mx);
    for (Pipeline* p : g_live)
        p->dump_frame();
}

void Pipeline::dump_frame()
{
    stream_.post([this] {
        const GLuint tex = stream_.last_texture();
        if (!tex || !read_fbo_) {
            LOG_WARN("no captured frame to write");
            return;
        }
        glBindFramebuffer(GL_READ_FRAMEBUFFER, read_fbo_);
        glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
        dump_read_framebuffer(width_, height_);
    });
}

Pipeline::Pipeline() : flow_(FlowControl::Config{}) {}

Pipeline::~Pipeline() { stop(); }

bool Pipeline::start(const Config& cfg, Handlers handlers)
{
    cfg_ = cfg;
    h_ = std::move(handlers);
    flow_.configure(FlowControl::Config{
        .min_in_flight = 2,
        .max_in_flight = 16,
        .frame_interval_ns = 1'000'000'000ULL / static_cast<uint64_t>(std::max(cfg.max_fps, 1)),
    });
    if (!egl_.init(cfg_.render_node))
        return false;
    PipeWireStream::Config sc;
    sc.node = cfg_.node;
    sc.width = cfg_.width;
    sc.height = cfg_.height;
    sc.max_fps = cfg_.max_fps;
    sc.require_max_fps = cfg_.virtual_monitor;
    sc.lift_rate_limit = cfg_.lift_rate_limit;
    sc.settle_ns = cfg_.settle_ns;
    pacer_.set_fps(cfg_.max_fps);
    stats_start_ = now_ns();
    {
        std::lock_guard lk(g_live_mx);
        g_live.insert(this);
    }
    return stream_.start(sc, &egl_,
                         {
                             .on_format = [this](int w, int h) { on_format(w, h); },
                             .on_frame = [this](const PipeWireStream::Frame& f) { on_frame(f); },
                             .on_cursor = h_.on_cursor,
                             .on_error = [this] { if (h_.on_error) h_.on_error(); },
                         });
}

void Pipeline::stop()
{
    {
        std::lock_guard lk(g_live_mx);
        g_live.erase(this);
    }
    stream_.invoke([this] { destroy_gl(); });
    stream_.stop();
}

void Pipeline::destroy_gl()
{
    encoders_.clear();  // drains pictures still in the encoders
    if (read_fbo_)
        glDeleteFramebuffers(1, &read_fbo_);
    if (hold_fbo_)
        glDeleteFramebuffers(1, &hold_fbo_);
    if (hold_tex_)
        glDeleteTextures(1, &hold_tex_);
    read_fbo_ = hold_fbo_ = hold_tex_ = 0;
    held_ = false;
}

void Pipeline::on_format(int width, int height)
{
    // The compositor may agree on the format again at the same size (new
    // buffers); that keeps the encoders and the client's surfaces.
    if (!encoders_.empty() && width == width_ && height == height_) {
        keyframe_ = true;
        return;
    }
    destroy_gl();
    no_hardware_ = false;  // a new size: NVENC may have memory again
    {
        std::lock_guard lk(mx_);
        encode_failures_ = 0;
    }
    // changed little: about 1 byte per 1000 pixels (an unchanged 4K screen
    // is a few hundred bytes, a line typed about a kilobyte, video tens)
    motion_ = Avc444Motion(Avc444Motion::Config{
        .adaptive = cfg_.encoder.avc444_adaptive,
        .still_bytes = 256 + static_cast<size_t>(width) * static_cast<size_t>(height) / 1024,
    });
    last_main_bytes_ = Avc444Motion::kUnknown;
    {
        std::lock_guard lk(mx_);
        still_bytes_ = motion_.still_bytes();
    }
    {
        std::lock_guard lk(mx_);
        partial_.clear();
        dropped_.clear();
        ready_.clear();
    }
    flow_.reset();
    pacer_.reset();
    keyframe_ = true;
    width_ = width;
    height_ = height;
    // bands (one per encoder engine unless asked), and tiles of them where a
    // band is larger than the encoders take
    const EncoderCaps caps = encoder_caps(cfg_.encoder.backend);
    bands_ = split_tiles(width, height, cfg_.bands > 0 ? cfg_.bands : default_bands(caps), caps);

    glGenFramebuffers(1, &read_fbo_);
    glGenTextures(1, &hold_tex_);
    glBindTexture(GL_TEXTURE_2D, hold_tex_);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, width, height);
    glBindTexture(GL_TEXTURE_2D, 0);
    glGenFramebuffers(1, &hold_fbo_);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, hold_fbo_);
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, hold_tex_, 0);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);

    encoder_retry_ms_ = 0;
    if (!make_encoders())
        retry_encoders();
}

// The band encoders, and the layout to the client. FALSE: none (all
// backends failed for a band: the GPU's encoder sessions or memory used up
// by others, say); the session stays and retry_encoders() tries again.
bool Pipeline::make_encoders()
{
    const int width = width_, height = height_;
    for (size_t i = 0; i < bands_.size(); i++) {
        EncoderConfig ec = cfg_.encoder;
        ec.width = bands_[i].width;
        ec.height = bands_[i].height;
        ec.band = static_cast<int>(i);
        ec.bands = static_cast<int>(bands_.size());
        ec.no_hardware = no_hardware_;
        // the cap's share by area
        ec.max_bitrate = band_bitrate(cfg_.encoder.max_bitrate, bands_[i].width * bands_[i].height, width * height);
        auto enc = create_encoder(ec, [this](EncodedPicture&& p) { on_picture(std::move(p)); });
        if (!enc) {
            LOG_WARN("cannot create an encoder for band %zu", i);
            encoders_.clear();
            return false;
        }
        encoders_.push_back(std::move(enc));
    }
    // AVC444 only if every band's encoder makes the views
    encoders_avc444_ = std::all_of(encoders_.begin(), encoders_.end(), [](const auto& e) { return e->avc444(); });
    {
        std::lock_guard lk(mx_);
        band_count_ = bands_.size();
        encoders_from_ = last_id_;
    }
    LOG_INFO("renderer %s, %dx%d in %zu tiles%s", egl_.renderer().c_str(), width, height, bands_.size(),
             std::any_of(bands_.begin(), bands_.end(), [&](const Band& b) { return b.width != width; })
                 ? " (bands wider than the encoders take split)"
                 : "");
    for (size_t i = 0; i < bands_.size(); i++)
        LOG_INFO("tile %zu: %dx%d at %d,%d, %s", i, bands_[i].width, bands_[i].height, bands_[i].x, bands_[i].y,
                 encoders_[i]->name());
    if (h_.on_layout)
        h_.on_layout(width, height, bands_);
    return true;
}

// No encoders: again after 250 ms, doubling up to 2 s, until they come or
// the size changes (on_format starts over). Frames meanwhile are held, the
// newest goes as a key frame once there are encoders.
void Pipeline::retry_encoders()
{
    encoder_retry_ms_ = encoder_retry_ms_ ? std::min(encoder_retry_ms_ * 2, 2000) : 250;
    LOG_WARN("no encoders for %dx%d, the session stays; trying again in %d ms", width_, height_,
             encoder_retry_ms_);
    const int w = width_, h = height_;
    timer_ = Timer::Encoders;
    stream_.call_at(now_ns() + static_cast<uint64_t>(encoder_retry_ms_) * 1'000'000ULL, [this, w, h] {
        timer_ = Timer::None;
        if (!encoders_.empty() || w != width_ || h != height_ || !hold_fbo_)
            return;
        if (!make_encoders()) {
            retry_encoders();
            return;
        }
        LOG_INFO("encoders for %dx%d after all", width_, height_);
        encoder_retry_ms_ = 0;
        keyframe_ = true;
        submit_held();
    });
}

// A frame for the encoders: its id, and whether it must be a key frame. Both
// at once: a failure on an encoder's thread (on_picture()) comes before the
// frame, which is the key frame then, or after it and drops it too.
uint32_t Pipeline::new_frame(uint64_t now, bool* keyframe)
{
    std::lock_guard lk(mx_);
    last_id_ = flow_.on_submit(now);
    if (keyframe)
        *keyframe = keyframe_.exchange(false);
    return last_id_;
}

// Frame FROM and those given to the encoders after it (they refer to it) are
// not sent: their pictures are dropped, no ack comes for them, and the next
// frame is a key frame.
void Pipeline::drop_frames_locked(uint32_t from)
{
    for (uint32_t id = from; id <= last_id_; id++) {
        dropped_.insert(id);
        partial_.erase(uint64_t{id} * 2);
        partial_.erase(uint64_t{id} * 2 + 1);
        flow_.forget(id);
    }
    while (dropped_.size() > 64)
        dropped_.erase(dropped_.begin());
    keyframe_ = true;
}

void Pipeline::drop_frame(uint32_t frame_id)
{
    std::lock_guard lk(mx_);
    drop_frames_locked(frame_id);
}

// A band's encoder failed the frame (NVENC out of memory mid-stream: the GPU
// is shared), when it was given or later, on the encoder's thread: the frame
// is dropped, and the picture goes again, as a still desktop sends no other.
void Pipeline::encode_failed(uint32_t frame_id)
{
    int row;
    {
        std::lock_guard lk(mx_);
        if (encoders_.empty() || frame_id <= encoders_from_)
            return;  // from encoders that are gone
        if (!dropped_.count(frame_id))  // on_picture() did; newer frames are good
            drop_frames_locked(frame_id);
        row = encode_failures_ + 1;
    }
    LOG_WARN("frame %u not encoded (%d in a row), dropped", frame_id, row);
    resend(count_failure());
}

// The newest picture is sent again: once the pacer lets it, to new encoders
// after a pause (not over and over at the frame rate).
void Pipeline::resend(bool new_encoders)
{
    if (!held_)
        if (const GLuint tex = stream_.last_texture())
            hold(tex, sent_pts_);
    // without encoders retry_encoders() has the timer
    if (held_ && !encoders_.empty())
        arm_held(new_encoders ? now_ns() + 250'000'000 : pacer_.due_ns(now_ns()));
}

// A frame the encoders did not take. Three in a row: the encoders are made
// again, on the CPU (Auto) until the size changes; true then.
bool Pipeline::count_failure()
{
    {
        std::lock_guard lk(mx_);
        failed_at_ = last_id_;
        if (++encode_failures_ < 3)
            return false;
        encode_failures_ = 0;
    }
    if (cfg_.encoder.backend == EncoderConfig::Backend::Auto && !no_hardware_) {
        no_hardware_ = true;
        LOG_WARN("frames not encoded three times in a row: encoders made again in software");
    } else {
        LOG_WARN("frames not encoded three times in a row: encoders made again");
    }
    encoders_.clear();
    if (!make_encoders())
        retry_encoders();
    return true;
}

void Pipeline::on_frame(const PipeWireStream::Frame& f)
{
    if (f.width != width_ || f.height != height_ || !hold_fbo_)
        return;
    if (encoders_.empty()) {
        // waiting for encoders (retry_encoders): the newest frame is kept
        hold(f.tex, f.pts_ns);
        return;
    }
    const uint64_t now = now_ns();
    {
        std::lock_guard lk(mx_);
        frames_in_++;
        cadence_in_.add(f.pts_ns ? f.pts_ns : now);
        asked_interval_ns_ = pacer_.interval_ns();
        frames_waited_ += output_enabled_ && !flow_.may_submit();
    }
    if (trace_latency())
        trace_frame(f, now);
    if (trace_frames_)
        LOG_INFO("frames: in pts %.3f buffer %u", static_cast<double>(f.pts_ns) / 1e6, f.tex);
    if (output_enabled_ && flow_.may_submit() && pacer_.take(now)) {
        {
            std::lock_guard lk(mx_);
            sent_on_arrival_++;
            if (held_due_ns_ && now > held_due_ns_)
                arrival_after_due_.push_back(now - held_due_ns_);
        }
        submit(f.tex, f.pts_ns, f.tex);
    } else {
        hold(f.tex, f.pts_ns);
        // early for the frame rate: goes once the pacer lets it, unless a
        // newer frame comes first
        if (output_enabled_ && flow_.may_submit())
            arm_held(pacer_.due_ns(now));
    }
    log_stats(now);
}

// Logs a frame whose brightness at one point (the middle, a quarter down)
// differs from the last one's: the picture react.py changes.
void Pipeline::trace_frame(const PipeWireStream::Frame& f, uint64_t now)
{
    glBindFramebuffer(GL_READ_FRAMEBUFFER, read_fbo_);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, f.tex, 0);
    uint8_t px[4] = {};
    glReadPixels(static_cast<GLint>(width_ / 2), static_cast<GLint>(height_ / 4), 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
    const bool white = px[1] >= 128;
    if (white != trace_white_)
        LOG_INFO("trace: frame turned %s, pts %.3f ms, here at %.3f ms", white ? "white" : "black",
                 static_cast<double>(f.pts_ns) / 1e6, static_cast<double>(now) / 1e6);
    trace_white_ = white;
}

void Pipeline::hold(GLuint tex, uint64_t pts_ns)
{
    glBindFramebuffer(GL_READ_FRAMEBUFFER, read_fbo_);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, hold_fbo_);
    glBlitFramebuffer(0, 0, width_, height_, 0, 0, width_, height_, GL_COLOR_BUFFER_BIT,
                      GL_NEAREST);
    held_ = wait_for_gpu_copies();
    if (!held_)
        return;
    held_pts_ = pts_ns;
    held_src_ = tex;
    std::lock_guard lk(mx_);
    frames_held_++;
}

void Pipeline::arm_held(uint64_t due_ns)
{
    // Once per due time: frames come several times a period (apps draw
    // faster than the monitor), the timer needs setting only when the due
    // time moves.
    if (timer_ == Timer::Held && held_due_ns_ == due_ns)
        return;
    held_due_ns_ = due_ns;
    timer_ = Timer::Held;
    stream_.call_at(due_ns, [this] {
        timer_ = Timer::None;
        submit_held();
    });
}

void Pipeline::submit_held()
{
    if (!held_ || !output_enabled_ || !flow_.may_submit() || encoders_.empty())
        return;
    const uint64_t now = now_ns();
    if (held_due_ns_ && now >= held_due_ns_) {
        std::lock_guard lk(mx_);
        timer_late_.push_back(now - held_due_ns_);
    }
    if (pacer_.take(now)) {
        held_due_ns_ = 0;
        submit(hold_tex_, held_pts_, held_src_);
    } else {
        arm_held(pacer_.due_ns(now));
    }
}

void Pipeline::submit(GLuint tex, uint64_t pts_ns, GLuint src)
{
    glBindFramebuffer(GL_READ_FRAMEBUFFER, read_fbo_);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    const uint64_t copy_ns = now_ns();
    bool copied = !test_copy_fails();
    for (size_t i = 0; i < encoders_.size() && (copied || i + 1 < encoders_.size()); i++) {
        if (!encoders_[i]->copy_in(bands_[i].x, bands_[i].y)) {
            copied = false;
            break;
        }
    }
    // also after a failed band: the others' copies still read the buffer
    const bool finished = wait_for_gpu_copies();
    if (!copied || !finished) {
        copy_failed(tex, pts_ns, src, !copied);
        return;
    }
    held_ = false;
    {
        std::lock_guard lk(mx_);
        cadence_out_.add(copy_ns);
        if (pts_ns && pts_ns <= copy_ns)
            sent_age_.push_back(copy_ns - pts_ns);
    }
    bool kf = false;
    const uint32_t id = new_frame(now_ns(), &kf);
    if (trace_frames_)
        LOG_INFO("frames: sent %u pts %.3f buffer %u%s", id, static_cast<double>(pts_ns) / 1e6, src,
                 tex == hold_tex_ ? " (held)" : "");
    if (pts_ns && pts_ns < sent_pts_)
        LOG_WARN("frame %u: pts %.3f ms older than the last one sent (%.3f ms)", id,
                 static_cast<double>(pts_ns) / 1e6, static_cast<double>(sent_pts_) / 1e6);
    if (pts_ns)
        sent_pts_ = pts_ns;
    const bool avc444 = avc444_.load() && encoders_avc444_;
    const bool aux = avc444 && motion_.full_colour(copy_ns, last_main_bytes_.load());
    submits_++;
    bool encoded = true;
    for (auto& e : encoders_) {
        e->set_aux(aux);
        encoded = e->encode(id, pts_ns, copy_ns, kf) && encoded;
    }
    // AVC444: the auxiliary views after all main ones
    for (auto& e : encoders_)
        encoded = e->encode_aux() && encoded;
    if (!encoded) {
        encode_failed(id);
        return;
    }
    if (avc444) {
        {
            std::lock_guard lk(mx_);
            (aux ? frames_full_ : frames_plain_)++;
        }
        if (!aux) {
            const uint64_t n = submits_;
            timer_ = Timer::Refine;  // replaces a pending one (none: a frame was just sent)
            stream_.call_at(motion_.refine_due_ns(), [this, n] {
                timer_ = Timer::None;
                refine(n);
            });
        }
    }
}

// A frame that did not get into the encoders (a band's copy failed, or the
// GPU did not finish). It has no id yet and nothing of it was encoded: the
// streams go on as they are. The picture is kept and tried again, the desktop
// may stand still from here on. ENCODER: an encoder's fault, counted as a
// picture it did not encode; a busy GPU is not.
void Pipeline::copy_failed(GLuint tex, uint64_t pts_ns, GLuint src, bool encoder)
{
    if (tex != hold_tex_)
        hold(tex, pts_ns);  // the compositor's buffer goes back
    held_src_ = src;
    LOG_WARN("a frame was not copied to the encoders, %s", held_ ? "trying again" : "dropped");
    resend(encoder && count_failure());
}

void Pipeline::refine(uint64_t submits)
{
    if (submits != submits_ || !motion_.refine_due_ns() || encoders_.empty())
        return;  // a frame came since: its own refine follows if it needs one
    if (held_)
        return;  // a newer frame waits for the flow control: it goes first
    if (!output_enabled_ || !avc444_ || !encoders_avc444_) {
        motion_.refined();
        return;
    }
    const uint64_t now = now_ns();
    if (!flow_.may_submit()) {
        timer_ = Timer::Refine;
        stream_.call_at(now + pacer_.interval_ns(), [this, submits] {
            timer_ = Timer::None;
            refine(submits);
        });
        return;
    }
    const uint32_t id = new_frame(now, nullptr);
    size_t done = 0;
    for (auto& e : encoders_)
        done += e->refine(id, now);
    motion_.refined();
    if (done != encoders_.size()) {
        // a band without it: the frame never completes; start anew
        LOG_ERR("AVC444: colour detail of %zu of %zu bands", done, encoders_.size());
        drop_frame(id);
        return;
    }
    std::lock_guard lk(mx_);
    frames_refine_++;
}

void Pipeline::on_picture(EncodedPicture&& pic)
{
    if (test_picture_fails()) {
        LOG_ERR("band %d: a picture failed (URDP_TEST_PICTURE_FAIL)", pic.band);
        pic.failed = true;
    }
    bool complete = false;
    if (pic.failed) {
        const uint32_t id = pic.frame_id;
        {
            // at once, before this encoder's next picture comes
            std::lock_guard lk(mx_);
            if (dropped_.count(id) || id <= encoders_from_)
                return;
            drop_frames_locked(id);
        }
        stream_.post([this, id] { encode_failed(id); });
        return;
    }
    {
        std::lock_guard lk(mx_);
        const bool aux = pic.part == EncodedPicture::Part::Aux;
        // a frame's numbers are its main views' (the colour detail alone:
        // bytes only)
        const bool detail = aux || pic.part == EncodedPicture::Part::Refine;
        const uint64_t key = uint64_t{pic.frame_id} * 2 + (aux ? 1 : 0);
        if (dropped_.count(pic.frame_id))
            return;
        Partial& p = partial_[key];
        p.frame.frame_id = pic.frame_id;
        p.frame.aux = aux;
        p.frame.bands.resize(band_count_);
        const size_t band = static_cast<size_t>(pic.band);
        if (band >= band_count_)
            return;
        p.frame.bands[band] = std::move(pic);
        if (++p.done == band_count_) {
            uint64_t done = 0;
            uint64_t copy = UINT64_MAX;
            uint64_t capture = 0;
            size_t bytes = 0, main = 0;
            bool idr = false;
            for (const auto& b : p.frame.bands) {
                done = std::max(done, b.done_ns);
                copy = std::min(copy, b.copy_ns);
                capture = b.capture_ns;
                bytes += b.data.size() + b.aux.size();
                main += b.data.size();
                idr = idr || b.keyframe;
            }
            if (!detail)
                last_main_bytes_ = idr ? Avc444Motion::kUnknown : main;
            stats_.push_back(
                {done - copy, capture && capture < done ? done - capture : 0, bytes, idr ? 0 : main, detail});
            ready_[key] = std::move(p.frame);
            partial_.erase(key);
            complete = true;
            if (key / 2 > failed_at_)
                encode_failures_ = 0;
        }
    }
    if (complete && h_.on_frame_ready)
        h_.on_frame_ready();
}

bool Pipeline::pop_frame(EncodedFrame* out)
{
    const uint64_t now = now_ns();
    bool got = false;
    {
        std::lock_guard lk(mx_);
        if (!ready_.empty()) {
            *out = std::move(ready_.begin()->second);
            ready_.erase(ready_.begin());
            got = true;
        }
    }
    if (got && !out->aux) {
        flow_.on_sent(out->frame_id, now);
        std::lock_guard lk(mx_);
        qoe_.on_sent(out->frame_id, now);
    }
    log_stats(now);
    return got;
}

void Pipeline::log_stats(uint64_t now)
{
    std::vector<uint64_t> enc;
    std::vector<uint64_t> lat;
    size_t bytes = 0;
    uint64_t in = 0;
    Cadence::Summary ci, co;
    std::vector<uint64_t> age, late, after_due;
    size_t on_arrival = 0;
    uint64_t held = 0;
    double secs = 0;
    std::vector<uint64_t> rtts, nets;
    uint64_t unknown = 0;
    uint64_t full = 0, plain = 0, refined = 0;
    std::vector<size_t> mains;
    size_t still = 0;
    QoeStats::Summary qoe;
    size_t shifts = 0;
    int64_t moved = 0;
    uint64_t waited = 0, asked_ns = 0;
    RateWatch::Say rate = RateWatch::Say::Nothing;
    {
        std::lock_guard lk(mx_);
        if (now - stats_start_ < kStatsPeriodNs)
            return;
        secs = static_cast<double>(now - stats_start_) / 1e9;
        for (const auto& s : stats_) {
            bytes += s.bytes;
            if (s.aux)
                continue;  // the frames' numbers are their main views'
            enc.push_back(s.encode_ns);
            if (s.latency_ns)
                lat.push_back(s.latency_ns);
            if (s.main_bytes)
                mains.push_back(s.main_bytes);
        }
        still = still_bytes_;
        in = frames_in_;
        held = frames_held_;
        stats_.clear();
        rtts.swap(ack_rtts_);
        nets.swap(net_rtts_);
        unknown = unknown_acks_;
        unknown_acks_ = 0;
        qoe = qoe_.take();
        frames_in_ = frames_held_ = 0;
        waited = frames_waited_;
        frames_waited_ = 0;
        asked_ns = asked_interval_ns_;
        rate = rate_watch_.take(secs, enc.size(), waited, asked_ns);
        full = frames_full_, plain = frames_plain_, refined = frames_refine_;
        frames_full_ = frames_plain_ = frames_refine_ = 0;
        // the picture standing (no frame for 200 ms) is no jerk
        ci = cadence_in_.take(200'000'000);
        co = cadence_out_.take(200'000'000);
        age.swap(sent_age_);
        late.swap(timer_late_);
        after_due.swap(arrival_after_due_);
        on_arrival = sent_on_arrival_;
        sent_on_arrival_ = 0;
        shifts = phase_shifts_;
        moved = phase_moved_ns_;
        phase_shifts_ = 0;
        phase_moved_ns_ = 0;
        stats_start_ = now;
    }
    const size_t n = enc.size();
    LOG_INFO("[stats] out %.1f fps, in %.1f fps, held %llu | encode p50 %.2f p95 %.2f ms | "
             "capture->encoded p50 %.2f p95 %.2f ms | %.1f Mbit/s | in flight %d/%d, rtt %.1f ms "
             "(encode %.1f + net %.1f)",
             static_cast<double>(n) / secs, static_cast<double>(in) / secs,
             static_cast<unsigned long long>(held), static_cast<double>(percentile(enc, 50)) / 1e6,
             static_cast<double>(percentile(enc, 95)) / 1e6,
             static_cast<double>(percentile(lat, 50)) / 1e6,
             static_cast<double>(percentile(lat, 95)) / 1e6,
             static_cast<double>(bytes) * 8 / 1e6 / secs, flow_.in_flight(), flow_.limit(),
             static_cast<double>(flow_.min_rtt_ns()) / 1e6, static_cast<double>(flow_.encode_ns()) / 1e6,
             static_cast<double>(flow_.min_net_rtt_ns()) / 1e6);
    if (rate == RateWatch::Say::Short)
        LOG_WARN("[rate] %.0f fps asked, %.1f sent: %llu frames waited for a full pipe (in flight %d/%d) | "
                 "encode p50 %.2f ms, a frame every %.2f ms asked | net %.1f ms, delivery %.1f ms",
                 1e9 / static_cast<double>(asked_ns), static_cast<double>(n) / secs,
                 static_cast<unsigned long long>(waited), flow_.in_flight(), flow_.limit(),
                 static_cast<double>(percentile(enc, 50)) / 1e6, static_cast<double>(asked_ns) / 1e6,
                 static_cast<double>(flow_.min_net_rtt_ns()) / 1e6,
                 static_cast<double>(flow_.delivery_interval_ns()) / 1e6);
    else if (rate == RateWatch::Say::Kept)
        LOG_INFO("[rate] %.0f fps asked: kept again (%.1f sent)", 1e9 / static_cast<double>(asked_ns),
                 static_cast<double>(n) / secs);
    LOG_INFO("[flow] acks %zu (+%llu unknown), ack rtt p50 %.1f p95 %.1f max %.1f ms, "
             "from sending p50 %.1f p95 %.1f ms | "
             "delivery %.1f ms | probing %d | output %d",
             rtts.size(), static_cast<unsigned long long>(unknown),
             static_cast<double>(percentile(rtts, 50)) / 1e6,
             static_cast<double>(percentile(rtts, 95)) / 1e6,
             static_cast<double>(rtts.empty() ? 0 : *std::max_element(rtts.begin(), rtts.end())) / 1e6,
             static_cast<double>(percentile(nets, 50)) / 1e6, static_cast<double>(percentile(nets, 95)) / 1e6,
             static_cast<double>(flow_.delivery_interval_ns()) / 1e6, flow_.probing() ? 1 : 0,
             output_enabled_ ? 1 : 0);
    if (full || plain || refined) {
        std::sort(mains.begin(), mains.end());
        LOG_INFO("[avc444] frames in full colour %llu, without the colour detail %llu, colour detail after %llu | "
                 "main view p50 %zu bytes (changed little below %zu)",
                 static_cast<unsigned long long>(full), static_cast<unsigned long long>(plain),
                 static_cast<unsigned long long>(refined), mains.empty() ? size_t{0} : mains[mains.size() / 2],
                 still);
    }
    {
        auto ms = [](uint64_t ns) { return static_cast<double>(ns) / 1e6; };
        if (ci.intervals || co.intervals)
            LOG_INFO("[cadence] from the compositor: interval p50 %.1f max %.1f ms, %zu gaps, %zu bunched | "
                     "to the encoder: min %.1f p50 %.1f max %.1f ms, %zu gaps, %zu bunched, %zu by the timer, %zu "
                     "on arrival (%zu after a missed timer, by p50 %.1f max %.1f ms) | "
                     "frames sent drawn before "
                     "p5 %.1f p50 %.1f p95 %.1f max %.1f ms | pacer timer late p50 %.1f p95 %.1f max %.1f ms | "
                     "moved to the client's refreshes %zu times, by %+.1f ms",
                     ms(ci.p50_ns), ms(ci.max_ns), ci.gaps, ci.bunched, ms(co.min_ns), ms(co.p50_ns), ms(co.max_ns),
                     co.gaps, co.bunched, late.size(), on_arrival, after_due.size(), ms(percentile(after_due, 50)),
                     ms(percentile(after_due, 100)), ms(percentile(age, 5)), ms(percentile(age, 50)), ms(percentile(age, 95)),
                     ms(percentile(age, 100)), ms(percentile(late, 50)), ms(percentile(late, 95)),
                     ms(percentile(late, 100)), shifts, static_cast<double>(moved) / 1e6);
    }
    if (qoe.frames)
        LOG_INFO("[qoe] frames %zu (%zu unmatched) | client start->end p50 %.1f p95 %.1f ms | "
                 "end->screen p50 %.1f p95 %.1f max %.1f ms | one-way delay over best p50 %.1f p95 %.1f ms",
                 qoe.frames, qoe.unmatched, qoe.start_end_p50_ms, qoe.start_end_p95_ms, qoe.end_screen_p50_ms,
                 qoe.end_screen_p95_ms, qoe.end_screen_max_ms, qoe.delay_var_p50_ms, qoe.delay_var_p95_ms);
}

void Pipeline::on_ack(uint32_t frame_id)
{
    if (frame_id & kAuxFrameBit)
        return;  // the auxiliary views of a frame: not flow controlled
    uint64_t rtt = 0, net = 0;
    const bool known = flow_.on_ack(frame_id, now_ns(), &rtt, &net);
    {
        std::lock_guard lk(mx_);
        if (known) {
            ack_rtts_.push_back(rtt);
            if (net)
                net_rtts_.push_back(net);
        } else {
            unknown_acks_++;
        }
    }
    stream_.post([this] { submit_held(); });
}

void Pipeline::on_qoe(uint32_t frame_id, uint32_t timestamp_ms, uint16_t start_end_ms, uint16_t end_screen_ms)
{
    if (frame_id & kAuxFrameBit)
        return;
    std::lock_guard lk(mx_);
    qoe_.on_qoe(frame_id, timestamp_ms, start_end_ms, end_screen_ms);
}

void Pipeline::shift_phase(int64_t shift_ns)
{
    stream_.post([this, shift_ns] {
        const int64_t step = phase_step(shift_ns, pacer_.interval_ns());
        pacer_.shift(step);
        // a frame waiting for its time: the time moved
        if (held_ && timer_ == Timer::Held)
            arm_held(pacer_.due_ns(now_ns()));
        std::lock_guard lk(mx_);
        phase_shifts_++;
        phase_moved_ns_ += step;
    });
}

void Pipeline::set_acks_suspended(bool suspended)
{
    flow_.set_acks_suspended(suspended);
}

void Pipeline::request_refresh()
{
    keyframe_ = true;
    stream_.post([this] { submit_held(); });
}

void Pipeline::set_output_enabled(bool enabled)
{
    output_enabled_ = enabled;
    if (enabled)
        request_refresh();
}

}  // namespace urdp
