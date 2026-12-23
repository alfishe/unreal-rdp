// SPDX-License-Identifier: GPL-3.0-or-later
#include "capture/pipewire_stream.h"

#include <cstdlib>
#include <cstring>
#include <mutex>
#include <time.h>

#include <pipewire/pipewire.h>
#include <spa/buffer/meta.h>
#include <spa/param/buffers.h>
#include <spa/param/video/format-utils.h>
#include <spa/pod/builder.h>

#include "capture/dmabuf_sync.h"
#include "capture/loop_call.h"
#include "util/log.h"

namespace urdp {

namespace {

// Room for the cursor metadata with a bitmap of w x h pixels.
constexpr int cursor_meta_size(int w, int h)
{
    return static_cast<int>(sizeof(spa_meta_cursor) + sizeof(spa_meta_bitmap)) + w * h * 4;
}

}  // namespace

struct PipeWireStream::Listener
{
    spa_hook hook{};
};

struct PipeWireCallbacks
{
    static void param_changed(void* data, uint32_t id, const spa_pod* param)
    {
        auto* self = static_cast<PipeWireStream*>(data);
        if (!param || id != SPA_PARAM_Format || self->stopping_)
            return;
        uint32_t media_type = 0;
        uint32_t media_subtype = 0;
        if (spa_format_parse(param, &media_type, &media_subtype) < 0 ||
            media_type != SPA_MEDIA_TYPE_video || media_subtype != SPA_MEDIA_SUBTYPE_raw)
            return;
        spa_video_info_raw info{};
        spa_format_video_raw_parse(param, &info);
        const spa_pod_prop* mod_prop = spa_pod_find_prop(param, nullptr, SPA_FORMAT_VIDEO_modifier);
        if (!mod_prop) {
            LOG_ERR("compositor offers no DMA-BUF stream");
            if (self->h_.on_error)
                self->h_.on_error();
            return;
        }

        uint8_t buf[4096];
        spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof(buf));
        const spa_pod* params[3];
        if (mod_prop->flags & SPA_POD_PROP_FLAG_DONT_FIXATE) {
            // Fixate on the compositor's preferred modifier (first after the default).
            const spa_pod* pm = &mod_prop->value;
            const uint32_t n = SPA_POD_CHOICE_N_VALUES(pm);
            const auto* vals = static_cast<const uint64_t*>(SPA_POD_CHOICE_VALUES(pm));
            const uint64_t chosen = vals[n > 1 ? 1 : 0];
            const auto& mods = self->egl_->modifiers();
            params[0] = self->build_format(&b, &chosen, 1, true);
            params[1] = self->build_format(&b, mods.data(), mods.size(), false);
            pw_stream_update_params(self->stream_, params, 2);
            return;
        }

        self->egl_->make_current();
        self->drop_imports();
        self->width_ = static_cast<int>(info.size.width);
        self->height_ = static_cast<int>(info.size.height);
        self->modifier_ = info.modifier;
        self->negotiated_ = true;
        LOG_INFO("stream %dx%d BGRx DMA-BUF, modifier 0x%llx, max %u/%u fps", self->width_,
                 self->height_, static_cast<unsigned long long>(info.modifier),
                 info.max_framerate.num, info.max_framerate.denom);
        self->rate_.on_format(info.max_framerate.denom
                                  ? static_cast<int>(info.max_framerate.num / info.max_framerate.denom)
                                  : 0,
                              self->width_ == self->cfg_.width && self->height_ == self->cfg_.height);

        // 6: up to two wait for the drawing to settle (settle_queue.h), one
        // is ours being used; the compositor draws into the others.
        // URDP_AB_PW_BUFFERS=N (A/B): N instead
        static const int n_buffers = [] {
            const char* e = std::getenv("URDP_AB_PW_BUFFERS");
            const int n = e ? std::atoi(e) : 0;
            return n >= 2 && n <= 16 ? n : 6;
        }();
        params[0] = static_cast<const spa_pod*>(spa_pod_builder_add_object(
            &b, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers, SPA_PARAM_BUFFERS_buffers,
            SPA_POD_CHOICE_RANGE_Int(n_buffers, 2, 16), SPA_PARAM_BUFFERS_dataType,
            SPA_POD_CHOICE_FLAGS_Int(1 << SPA_DATA_DmaBuf)));
        params[1] = static_cast<const spa_pod*>(spa_pod_builder_add_object(
            &b, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta, SPA_PARAM_META_type,
            SPA_POD_Id(SPA_META_Header), SPA_PARAM_META_size,
            SPA_POD_Int(sizeof(spa_meta_header))));
        params[2] = static_cast<const spa_pod*>(spa_pod_builder_add_object(
            &b, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta, SPA_PARAM_META_type,
            SPA_POD_Id(SPA_META_Cursor), SPA_PARAM_META_size,
            SPA_POD_CHOICE_RANGE_Int(cursor_meta_size(64, 64), cursor_meta_size(1, 1),
                                     cursor_meta_size(384, 384))));
        pw_stream_update_params(self->stream_, params, 3);
        if (self->h_.on_format)
            self->h_.on_format(self->width_, self->height_);
        self->frame_retries_ = 0;
        self->frame_watch(true);
        if (const char* ms = std::getenv("URDP_TEST_DROP_AFTER_FORMAT_MS"))
            self->drop_until_ns_ = now_ns() + static_cast<uint64_t>(std::atoi(ms)) * 1'000'000ULL;
    }

    static void remove_buffer(void* data, pw_buffer* pwb)
    {
        auto* self = static_cast<PipeWireStream*>(data);
        self->settle_.remove(pwb);
        if (self->last_buffer_ == pwb)
            self->last_buffer_ = nullptr;
        auto it = self->imported_.find(pwb);
        if (it == self->imported_.end())
            return;
        self->egl_->make_current();
        self->egl_->destroy_texture(it->second.image, it->second.tex);
        self->imported_.erase(it);
    }

    // Every buffer may carry a pointer change, even one whose picture is
    // skipped or that has no picture at all.
    static void cursor(PipeWireStream* self, pw_buffer* pwb)
    {
        if (!self->h_.on_cursor)
            return;
        spa_meta* meta = spa_buffer_find_meta(pwb->buffer, SPA_META_Cursor);
        if (!meta || !meta->data)
            return;
        CursorMeta m;
        if (!parse_cursor_meta(meta->data, meta->size, &m)) {
            if (!self->bad_cursor_logged_)
                LOG_WARN("malformed or unsupported cursor metadata ignored");
            self->bad_cursor_logged_ = true;
            return;
        }
        if (m.valid)
            self->h_.on_cursor(m);
    }

    static void process(void* data)
    {
        auto* self = static_cast<PipeWireStream*>(data);
        pw_buffer* pwb = nullptr;
        while (pw_buffer* next = pw_stream_dequeue_buffer(self->stream_)) {
            cursor(self, next);
            if (pwb)
                pw_stream_queue_buffer(self->stream_, pwb);  // newest wins
            pwb = next;
        }
        if (!pwb)
            return;
        if (self->stopping_) {
            pw_stream_queue_buffer(self->stream_, pwb);
            return;
        }
        if (self->drop_until_ns_ && now_ns() < self->drop_until_ns_) {
            pw_stream_queue_buffer(self->stream_, pwb);  // test hook, see header
            return;
        }
        spa_data& d = pwb->buffer->datas[0];
        if (self->negotiated_ && d.type == SPA_DATA_DmaBuf && d.chunk->size != 0 &&
            self->egl_->make_current()) {
            // The compositor may still be drawing into it. Wait for its
            // writes if the driver puts fences on the buffer; without any
            // (NVIDIA), give the drawing time to finish.
            const DmaBufWait w = wait_for_dmabuf_writes(static_cast<int>(d.fd), 100);
            self->sync_counts_[static_cast<int>(w)]++;
            if (w == DmaBufWait::TimedOut) {
                pw_stream_queue_buffer(self->stream_, pwb);
                return;
            }
            if (w == DmaBufWait::Waited)
                self->fences_seen_ = true;
            uint64_t due = now_ns();
            if (!self->fences_seen_ && self->cfg_.settle_ns) {
                auto* hd = static_cast<spa_meta_header*>(
                    spa_buffer_find_meta_data(pwb->buffer, SPA_META_Header, sizeof(spa_meta_header)));
                const uint64_t pts = (hd && hd->pts > 0) ? static_cast<uint64_t>(hd->pts) : 0;
                const uint64_t wait = settle_wait_ns(pts, due, self->cfg_.settle_ns);
                if (wait)
                    self->settle_waits_++;
                due += wait;
            }
            self->settle(self->settle_.arrive(pwb, due, now_ns()));
            return;
        }
        pw_stream_queue_buffer(self->stream_, pwb);
        if (self->negotiated_ && self->rate_.on_frame()) {
            LOG_INFO("monitor at %d Hz, the compositor's frame rate limit raised to %d", self->cfg_.max_fps,
                     self->rate_.offer_fps());
            self->renegotiate();
        }
    }

    static void state_changed(void* data, pw_stream_state, pw_stream_state state, const char* error)
    {
        auto* self = static_cast<PipeWireStream*>(data);
        LOG_INFO("stream state: %s%s%s", pw_stream_state_as_string(state), error ? " - " : "",
                 error ? error : "");
        if (state == PW_STREAM_STATE_ERROR && error && std::strstr(error, "no more input formats"))
            LOG_ERR("the compositor has no buffer this GPU can import: with two GPUs it renders on the other "
                    "one (packaging/udev/61-unreal-rdp-headless-nvidia.rules, docs/user/running.md)");
        if (state == PW_STREAM_STATE_ERROR && self->h_.on_error)
            self->h_.on_error();
    }
};

namespace {

const pw_stream_events kStreamEvents = [] {
    pw_stream_events e{};
    e.version = PW_VERSION_STREAM_EVENTS;
    e.state_changed = PipeWireCallbacks::state_changed;
    e.param_changed = PipeWireCallbacks::param_changed;
    e.remove_buffer = PipeWireCallbacks::remove_buffer;
    e.process = PipeWireCallbacks::process;
    return e;
}();

}  // namespace

PipeWireStream::PipeWireStream() : listener_(new Listener) {}

PipeWireStream::~PipeWireStream()
{
    stop();
    delete listener_;
}

const spa_pod* PipeWireStream::build_format(spa_pod_builder* b, const uint64_t* mods, size_t n,
                                            bool fixate) const
{
    spa_pod_frame f[2];
    spa_pod_builder_push_object(b, &f[0], SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat);
    spa_pod_builder_add(b, SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
                        SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
                        SPA_FORMAT_VIDEO_format, SPA_POD_Id(SPA_VIDEO_FORMAT_BGRx), 0);
    if (fixate) {
        spa_pod_builder_prop(b, SPA_FORMAT_VIDEO_modifier, SPA_POD_PROP_FLAG_MANDATORY);
        spa_pod_builder_long(b, static_cast<int64_t>(mods[0]));
    } else {
        spa_pod_builder_prop(b, SPA_FORMAT_VIDEO_modifier,
                             SPA_POD_PROP_FLAG_MANDATORY | SPA_POD_PROP_FLAG_DONT_FIXATE);
        spa_pod_builder_push_choice(b, &f[1], SPA_CHOICE_Enum, 0);
        spa_pod_builder_long(b, static_cast<int64_t>(mods[0]));  // default
        for (size_t i = 0; i < n; i++)
            spa_pod_builder_long(b, static_cast<int64_t>(mods[i]));
        spa_pod_builder_pop(b, &f[1]);
    }
    spa_rectangle size = SPA_RECTANGLE(static_cast<uint32_t>(cfg_.width),
                                       static_cast<uint32_t>(cfg_.height));
    spa_fraction zero = SPA_FRACTION(0, 1);
    spa_fraction max_fps = SPA_FRACTION(static_cast<uint32_t>(rate_.offer_fps()), 1);
    spa_fraction min_fps = SPA_FRACTION(1, 1);
    spa_fraction top_fps = SPA_FRACTION(1000, 1);
    // A virtual monitor takes this size, and its refresh rate is the
    // negotiated maximum frame rate.
    spa_pod_builder_add(b, SPA_FORMAT_VIDEO_size, SPA_POD_Rectangle(&size),
                        SPA_FORMAT_VIDEO_framerate, SPA_POD_Fraction(&zero), 0);
    // Exactly this rate is a plain value, not a range of one value:
    // PipeWire (1.0) intersects two ranges without checking that they
    // overlap, so [1000, 1000] matched mutter's [1, 120] and came out as
    // 120. A plain value is checked against the other side's range.
    if (cfg_.require_max_fps)
        spa_pod_builder_add(b, SPA_FORMAT_VIDEO_maxFramerate, SPA_POD_Fraction(&max_fps), 0);
    else
        spa_pod_builder_add(b, SPA_FORMAT_VIDEO_maxFramerate,
                            SPA_POD_CHOICE_RANGE_Fraction(&max_fps, &min_fps, &top_fps), 0);
    return static_cast<const spa_pod*>(spa_pod_builder_pop(b, &f[0]));
}

bool PipeWireStream::start(const Config& cfg, EglContext* egl, Handlers handlers)
{
    static std::once_flag pw_once;
    std::call_once(pw_once, [] { pw_init(nullptr, nullptr); });
    cfg_ = cfg;
    rate_ = RateLift(cfg.max_fps, cfg.require_max_fps && cfg.lift_rate_limit);
    egl_ = egl;
    h_ = std::move(handlers);
    stopping_ = false;

    loop_ = pw_thread_loop_new("urdp-capture", nullptr);
    if (!loop_)
        return false;
    context_ = pw_context_new(pw_thread_loop_get_loop(loop_), nullptr, 0);
    if (!context_ || pw_thread_loop_start(loop_) < 0)
        return false;
    if (!mail_.open(loop_))
        return false;
    pw_thread_loop_lock(loop_);
    bool ok = false;
    do {
        core_ = pw_context_connect(context_, nullptr, 0);
        if (!core_) {
            LOG_ERR("cannot connect to PipeWire");
            break;
        }
        // The node asked for or none. Left to itself WirePlumber links the
        // stream to another video source (a camera, gamescope) when the node
        // is not there or goes away, and the other side's stream may fail on
        // our formats.
        stream_ = pw_stream_new(core_, "unreal-rdp",
                                pw_properties_new(PW_KEY_MEDIA_TYPE, "Video", PW_KEY_MEDIA_CATEGORY,
                                                  "Capture", PW_KEY_MEDIA_ROLE, "Screen",
                                                  "node.dont-reconnect", "true",
                                                  "node.dont-fallback", "true", nullptr));
        if (!stream_)
            break;
        pw_stream_add_listener(stream_, &listener_->hook, &kStreamEvents, this);
        uint8_t buf[4096];
        spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof(buf));
        const auto& mods = egl_->modifiers();
        const spa_pod* params[1] = {build_format(&b, mods.data(), mods.size(), false)};
        if (pw_stream_connect(stream_, PW_DIRECTION_INPUT, cfg_.node,
                              static_cast<pw_stream_flags>(PW_STREAM_FLAG_AUTOCONNECT), params,
                              1) < 0) {
            LOG_ERR("pw_stream_connect failed");
            break;
        }
        ok = true;
    } while (false);
    pw_thread_loop_unlock(loop_);
    return ok;
}

void PipeWireStream::settle(const SettleQueue::Actions& a)
{
    for (void* b : a.give_back)
        pw_stream_queue_buffer(stream_, static_cast<pw_buffer*>(b));
    if (a.timer_ns) {
        const uint64_t gen = ++settle_gen_;
        settle_timer_.set(a.timer_ns, [this, gen] {
            post([this, gen] {
                if (gen == settle_gen_ && stream_)
                    settle(settle_.fire(now_ns()));
            });
        });
    }
    if (a.use)
        use_buffer(static_cast<pw_buffer*>(a.use));
}

void PipeWireStream::use_buffer(pw_buffer* pwb)
{
    if (stopping_) {
        pw_stream_queue_buffer(stream_, pwb);
        return;
    }
    spa_data& d = pwb->buffer->datas[0];
    auto it = imported_.find(pwb);
    if (it == imported_.end()) {
        PipeWireStream::Imported imp;
        DmaBufPlane plane{static_cast<int>(d.fd), d.chunk->offset, static_cast<uint32_t>(d.chunk->stride)};
        if (egl_->import(plane, width_, height_, modifier_, &imp.image, &imp.tex))
            it = imported_.emplace(pwb, imp).first;
    }
    if (it != imported_.end() && h_.on_frame) {
        PipeWireStream::Frame f;
        f.tex = it->second.tex;
        f.width = width_;
        f.height = height_;
        auto* h = static_cast<spa_meta_header*>(
            spa_buffer_find_meta_data(pwb->buffer, SPA_META_Header, sizeof(spa_meta_header)));
        f.pts_ns = (h && h->pts > 0) ? static_cast<uint64_t>(h->pts) : 0;
        last_buffer_ = pwb;
        frame_watch(false);
        h_.on_frame(f);
    }
    pw_stream_queue_buffer(stream_, pwb);
    if (negotiated_ && rate_.on_frame()) {
        LOG_INFO("monitor at %d Hz, the compositor's frame rate limit raised to %d", cfg_.max_fps, rate_.offer_fps());
        renegotiate();
    }
}

void PipeWireStream::drop_imports()
{
    for (auto& [pwb, imp] : imported_)
        egl_->destroy_texture(imp.image, imp.tex);
    imported_.clear();
}

void PipeWireStream::stop()
{
    if (!loop_)
        return;
    // the last GL work: a frame or a format that still comes must not take the
    // context again (stop() frees the buffers on another thread)
    invoke([this] {
        drop_imports();
        stopping_ = true;
        egl_->release_current();
    });
    LOG_INFO("compositor buffers: %llu without pending writes, %llu waited for, %llu dropped (writing "
             "over 100 ms), %llu not checkable; %llu given time to settle",
             static_cast<unsigned long long>(sync_counts_[0]), static_cast<unsigned long long>(sync_counts_[1]),
             static_cast<unsigned long long>(sync_counts_[2]), static_cast<unsigned long long>(sync_counts_[3]),
             static_cast<unsigned long long>(settle_waits_));
    // nothing from other threads from now on
    deadline_.stop();
    settle_timer_.stop();
    mail_.close();
    pw_thread_loop_lock(loop_);
    if (frame_timer_) {
        pw_loop_destroy_source(pw_thread_loop_get_loop(loop_), frame_timer_);
        frame_timer_ = nullptr;
    }
    settle_.clear();  // the stream takes its buffers back
    if (stream_) {
        pw_stream_destroy(stream_);
        stream_ = nullptr;
    }
    if (core_) {
        pw_core_disconnect(core_);
        core_ = nullptr;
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

void PipeWireStream::invoke(const std::function<void()>& fn)
{
    EglContext* egl = egl_;
    mail_.call([&] {
        egl->make_current();
        fn();
    });
}

void PipeWireStream::post(std::function<void()> fn)
{
    mail_.post([this, fn = std::move(fn)] {
        if (stopping_)
            return;
        egl_->make_current();
        fn();
    });
}

void PipeWireStream::frame_watch(bool arm)
{
    constexpr int kWaitMs = 250;
    constexpr int kRetries = 4;
    static const bool off = std::getenv("URDP_TEST_NO_FRAME_WATCH") != nullptr;
    if (off)
        return;
    pw_loop* loop = pw_thread_loop_get_loop(loop_);
    if (!frame_timer_) {
        if (!arm)
            return;
        frame_timer_ = pw_loop_add_timer(
            loop,
            [](void* data, uint64_t) {
                auto* self = static_cast<PipeWireStream*>(data);
                if (!self->stream_ || self->frame_retries_ >= kRetries)
                    return;
                self->frame_retries_++;
                LOG_INFO("no frame since the format change, asking the compositor again");
                pw_stream_set_active(self->stream_, false);
                pw_stream_set_active(self->stream_, true);
                self->frame_watch(true);
            },
            this);
        if (!frame_timer_)
            return;
    }
    timespec value{0, 0};
    if (arm)
        value = timespec{0, kWaitMs * 1'000'000L};
    pw_loop_update_timer(loop, frame_timer_, &value, nullptr, false);
}

void PipeWireStream::call_at(uint64_t mono_ns, std::function<void()> fn)
{
    if (!loop_)
        return;
    // the loop's thread: what the deadline posts runs only if no later
    // call_at() came meanwhile (one at a time, as documented)
    const uint64_t gen = ++call_gen_;
    deadline_.set(mono_ns, [this, gen, fn = std::move(fn)]() mutable {
        post([this, gen, fn = std::move(fn)] {
            if (gen == call_gen_)
                fn();
        });
    });
}

GLuint PipeWireStream::last_texture() const
{
    auto it = imported_.find(last_buffer_);
    return it != imported_.end() ? it->second.tex : 0;
}

void PipeWireStream::resize(int width, int height)
{
    post([this, width, height] {
        if (!stream_ || (width == cfg_.width && height == cfg_.height))
            return;
        LOG_INFO("asking the compositor for %dx%d", width, height);
        cfg_.width = width;
        cfg_.height = height;
        rate_.on_resize();  // the monitor takes the frame rate offered with the size
        renegotiate();
    });
}

void PipeWireStream::renegotiate()
{
    if (!stream_)
        return;
    // offering the formats again renegotiates them
    uint8_t buf[4096];
    spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof(buf));
    const auto& mods = egl_->modifiers();
    const spa_pod* params[1] = {build_format(&b, mods.data(), mods.size(), false)};
    pw_stream_update_params(stream_, params, 1);
}

}  // namespace urdp
