// SPDX-License-Identifier: GPL-3.0-or-later
#include "encode/software_gl.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>

#define GL_GLEXT_PROTOTYPES 1
#include <GL/gl.h>
#include <GL/glext.h>

#include "encode/avc444_split_gl.h"
#include "util/log.h"

namespace urdp {

int software_threads(const EncoderConfig& cfg)
{
    if (cfg.sw_threads > 0)
        return cfg.sw_threads;
    const int cpus = static_cast<int>(std::max(1u, std::thread::hardware_concurrency()));
    // the band's share, leaving a quarter for the rest (capture, compositor)
    return std::clamp(cpus * 3 / 4 / std::max(1, cfg.bands), 1, 32);
}

struct SoftwareGlEncoder::Impl
{
    enum class SlotState { Free, Copied, Encoding };

    struct Slot
    {
        GLuint main = 0;  // the main view, NV12 in an R8 texture
        GLuint aux = 0;   // the auxiliary view (AVC444), the same
        GLuint pbo = 0;
        // persistently mapped pbo: the main view, then (AVC444) the
        // auxiliary one; they stay until the next copy_in() into the slot
        const uint8_t* mapped = nullptr;
        GLsync fence = nullptr;
        SlotState state = SlotState::Free;
        uint32_t frame_id = 0;
        bool keyframe = false;
        bool with_aux = false;  // both views encoded
        bool refine = false;    // the auxiliary view alone (refine())
        uint64_t capture_ns = 0;
        uint64_t copy_ns = 0;
    };

    EncoderConfig cfg;
    PictureSink sink;
    std::unique_ptr<SoftwareCodec> codec;
    bool own_inputs = false;  // the codec's textures: no read-back
    std::string name;
    int enc_w = 0, enc_h = 0;
    Avc444SplitGl split;
    std::vector<Slot> slots;
    int next_slot = 0;
    int copied_slot = -1;
    bool avc444 = false;           // the auxiliary view read back and encoded
    std::atomic<bool> aux_on{true};  // set_aux()
    int refine_slot = -1;          // the last picture, encoded without its auxiliary view
    size_t view_size = 0;          // bytes of one view (NV12)

    std::mutex mx;
    std::condition_variable cv;
    std::deque<int> queue;  // slots to encode, in order (the one encoding taken off)
    bool stop = false;
    std::thread worker;
    // the encoder thread's: the picture in cached memory. The mapped buffer
    // is read once, in order: the codec's many scattered reads would be
    // slow from memory the GPU writes
    std::vector<uint8_t> pic, aux_pic;

    ~Impl();
    bool open(SoftwareKind kind);
    void encode_loop();
};

SoftwareGlEncoder::Impl::~Impl()
{
    {
        std::lock_guard lk(mx);
        stop = true;
    }
    cv.notify_all();
    if (worker.joinable())
        worker.join();
    for (auto& s : slots) {
        if (s.fence)
            glDeleteSync(s.fence);
        if (s.pbo) {
            if (s.mapped) {
                glBindBuffer(GL_PIXEL_PACK_BUFFER, s.pbo);
                glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
                glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
            }
            glDeleteBuffers(1, &s.pbo);
        }
        if (!own_inputs) {
            GLuint t[2] = {s.main, s.aux};
            glDeleteTextures(2, t);
        }
    }
}

bool SoftwareGlEncoder::Impl::open(SoftwareKind kind)
{
    // the views' size: the band aligned to 16, its last column and row
    // repeated (as for AVC444; clients show the band's own rectangle)
    enc_w = (cfg.width + 15) / 16 * 16;
    enc_h = (cfg.height + 15) / 16 * 16;
    avc444 = cfg.avc444 != EncoderConfig::Avc444::Off;
    switch (kind) {
    case SoftwareKind::X264:
        codec = make_x264(cfg, enc_w, enc_h);
        break;
    case SoftwareKind::OpenH264:
        codec = make_openh264(cfg, enc_w, enc_h);
        break;
    case SoftwareKind::Mpp:
#ifdef URDP_MPP
        codec = make_mpp(cfg, enc_w, enc_h);
#endif
        break;
    }
    if (!codec)
        return false;
    own_inputs = codec->own_inputs();
    if (!split.init(own_inputs))
        return false;
    name = std::string(codec->name()) + (own_inputs ? " (hardware)" : " (software)");
    view_size = static_cast<size_t>(enc_w) * enc_h * 3 / 2;
    const GLsizeiptr size = static_cast<GLsizeiptr>(view_size) * (avc444 ? 2 : 1);
    slots.resize(static_cast<size_t>(std::max(cfg.depth, 1)));
    for (auto& s : slots) {
        if (own_inputs) {
            const int i = static_cast<int>(&s - slots.data());
            s.main = codec->input(i, 0);
            s.aux = codec->input(i, 1);  // the shader writes both
            if (!s.main || !s.aux)
                return false;
            continue;
        }
        for (GLuint* t : {&s.main, &s.aux}) {
            glGenTextures(1, t);
            glBindTexture(GL_TEXTURE_RECTANGLE, *t);
            glTexStorage2D(GL_TEXTURE_RECTANGLE, 1, GL_R8, enc_w, enc_h * 3 / 2);
        }
        glBindTexture(GL_TEXTURE_RECTANGLE, 0);
        glGenBuffers(1, &s.pbo);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, s.pbo);
        const GLbitfield flags = GL_MAP_READ_BIT | GL_MAP_PERSISTENT_BIT | GL_MAP_COHERENT_BIT;
        // in system memory: the CPU reads it
        glBufferStorage(GL_PIXEL_PACK_BUFFER, size, nullptr, flags | GL_CLIENT_STORAGE_BIT);
        s.mapped = static_cast<const uint8_t*>(glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, size, flags));
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        if (!s.mapped) {
            LOG_ERR("band %d: cannot map a pixel buffer (0x%x)", cfg.band, glGetError());
            return false;
        }
    }
    pic.resize(own_inputs ? 0 : view_size);
    aux_pic.resize(avc444 && !own_inputs ? view_size : 0);
    worker = std::thread([this] { encode_loop(); });
    LOG_INFO("%s band %d: %dx%d, qp %d%s, cap %.1f Mbit/s (0: none), %d threads, depth %zu, BT.709 full range%s", codec->name(),
             cfg.band, enc_w, enc_h, cfg.qp, cfg.max_bitrate ? " at least" : "", cfg.max_bitrate / 1e6,
             own_inputs ? 1 : software_threads(cfg), slots.size(),
             !avc444 ? "" : cfg.avc444 == EncoderConfig::Avc444::V2 ? ", AVC444v2 views" : ", AVC444 views");
    return true;
}

void SoftwareGlEncoder::Impl::encode_loop()
{
    for (;;) {
        int idx;
        {
            std::unique_lock lk(mx);
            cv.wait(lk, [this] { return stop || !queue.empty(); });
            if (queue.empty())
                return;
            idx = queue.front();
            queue.pop_front();
        }
        Slot& s = slots[static_cast<size_t>(idx)];
        if (!own_inputs && !s.refine)
            std::memcpy(pic.data(), s.mapped, view_size);
        if (!own_inputs && s.with_aux)
            std::memcpy(aux_pic.data(), s.mapped + view_size, view_size);
        auto picture = [&](EncodedPicture::Part part) {
            EncodedPicture out;
            out.frame_id = s.frame_id;
            out.band = cfg.band;
            out.keyframe = s.keyframe;
            out.capture_ns = s.capture_ns;
            out.copy_ns = s.copy_ns;
            out.aux_v2 = cfg.avc444 == EncoderConfig::Avc444::V2;
            out.part = part;
            return out;
        };
        const bool with_aux = s.with_aux, refine = s.refine, split = with_aux && cfg.avc444_split && !refine;
        EncodedPicture out = picture(refine ? EncodedPicture::Part::Refine
                                     : split ? EncodedPicture::Part::Main
                                             : EncodedPicture::Part::All);
        EncodedPicture aux_out = split ? picture(EncodedPicture::Part::Aux) : EncodedPicture{};
        // the slot is free once copied out: the next picture can go in; a
        // codec's own inputs are read while it encodes, free after that
        auto release = [&] {
            {
                std::lock_guard lk(mx);
                s.state = SlotState::Free;
            }
            cv.notify_all();
        };
        if (!own_inputs)
            release();
        const size_t ysize = static_cast<size_t>(enc_w) * enc_h;
        // the main view first, then (one stream) the auxiliary one
        bool ok = refine || (own_inputs ? codec->encode_input(idx, 0, out.keyframe, &out.data)
                                        : codec->encode(pic.data(), pic.data() + ysize, out.keyframe, &out.data));
        if (ok && split) {
            out.done_ns = now_ns();
            sink(std::move(out));
            out = std::move(aux_out);
        }
        if (ok && with_aux)
            ok = own_inputs ? codec->encode_input(idx, 1, false, &out.aux)
                            : codec->encode(aux_pic.data(), aux_pic.data() + ysize, false, &out.aux);
        if (own_inputs)
            release();
        out.done_ns = now_ns();
        out.failed = !ok;
        sink(std::move(out));
    }
}

std::unique_ptr<SoftwareGlEncoder> SoftwareGlEncoder::create(SoftwareKind kind, const EncoderConfig& cfg,
                                                             PictureSink sink)
{
    auto impl = std::make_unique<Impl>();
    impl->cfg = cfg;
    impl->sink = std::move(sink);
    if (!impl->open(kind))
        return nullptr;
    return std::unique_ptr<SoftwareGlEncoder>(new SoftwareGlEncoder(std::move(impl)));
}

SoftwareGlEncoder::SoftwareGlEncoder(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
SoftwareGlEncoder::~SoftwareGlEncoder() = default;

const char* SoftwareGlEncoder::name() const { return impl_->name.c_str(); }
bool SoftwareGlEncoder::avc444() const { return impl_->avc444; }
void SoftwareGlEncoder::set_aux(bool on) { impl_->aux_on = on; }

EncoderCaps software_caps(SoftwareKind kind)
{
    EncoderCaps c;
    if (kind == SoftwareKind::Mpp) {
#ifdef URDP_MPP
        // RKVENC takes H.264 up to 8192 either way
        c.available = mpp_available();
        c.max_width = c.max_height = 8192;
        c.min_width = kMppMinWidth;
        c.min_height = kMppMinHeight;
        c.engines = mpp_encoder_cores();
#endif
    } else if (kind == SoftwareKind::X264) {
        c.available = x264_available();
        c.max_width = c.max_height = 16384;
    } else {
        c.available = openh264_available();
        c.max_macroblocks = 36864;
    }
    return c;
}

bool SoftwareGlEncoder::copy_in(int src_x, int src_y)
{
    Impl& m = *impl_;
    // a copy never encoded (another band's failed): its input is taken again,
    // nobody else would free it
    if (m.copied_slot >= 0) {
        m.next_slot = m.copied_slot;
        m.slots[static_cast<size_t>(m.copied_slot)].state = Impl::SlotState::Free;
        m.copied_slot = -1;
    }
    const int idx = m.next_slot;
    Impl::Slot& s = m.slots[static_cast<size_t>(idx)];
    {
        std::unique_lock lk(m.mx);
        m.cv.wait(lk, [&] { return s.state == Impl::SlotState::Free; });
    }
    m.refine_slot = -1;  // its views are about to go
    GLint src = 0;
    glGetFramebufferAttachmentParameteriv(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                          GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME, &src);
    // the main view is the same in both versions
    const Avc444Version v = m.cfg.avc444 == EncoderConfig::Avc444::V1 ? Avc444Version::V1 : Avc444Version::V2;
    if (!src || !m.split.split(v, static_cast<GLuint>(src), src_x, src_y, m.cfg.width, m.cfg.height, s.main,
                               s.aux, m.enc_w, m.enc_h))
        return false;
    if (!m.own_inputs) {
        // the views into the mapped buffer, without waiting for them here (the
        // auxiliary one always with AVC444: refine() may want it later)
        glBindBuffer(GL_PIXEL_PACK_BUFFER, s.pbo);
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glBindTexture(GL_TEXTURE_RECTANGLE, s.main);
        glGetTexImage(GL_TEXTURE_RECTANGLE, 0, GL_RED, GL_UNSIGNED_BYTE, nullptr);
        if (m.avc444) {
            glBindTexture(GL_TEXTURE_RECTANGLE, s.aux);
            glGetTexImage(GL_TEXTURE_RECTANGLE, 0, GL_RED, GL_UNSIGNED_BYTE,
                          reinterpret_cast<void*>(static_cast<uintptr_t>(m.view_size)));
        }
        glBindTexture(GL_TEXTURE_RECTANGLE, 0);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    }
    if (s.fence)
        glDeleteSync(s.fence);
    s.fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    const GLenum ge = glGetError();
    if (ge != GL_NO_ERROR || !s.fence) {
        LOG_ERR("band %d: reading the picture back failed 0x%x", m.cfg.band, ge);
        return false;
    }
    s.state = Impl::SlotState::Copied;
    m.copied_slot = idx;
    m.next_slot = (idx + 1) % static_cast<int>(m.slots.size());
    return true;
}

bool SoftwareGlEncoder::encode(uint32_t frame_id, uint64_t capture_ns, uint64_t copy_ns, bool keyframe)
{
    Impl& m = *impl_;
    if (m.copied_slot < 0)
        return false;
    Impl::Slot& s = m.slots[static_cast<size_t>(m.copied_slot)];
    m.copied_slot = -1;
    // the picture in the buffer (the GPU's split and copy: about a
    // millisecond); the encoder thread reads it from there
    const GLenum w = glClientWaitSync(s.fence, GL_SYNC_FLUSH_COMMANDS_BIT, 1'000'000'000);
    if (w != GL_ALREADY_SIGNALED && w != GL_CONDITION_SATISFIED) {
        LOG_ERR("band %d: the GPU did not finish the picture (0x%x)", m.cfg.band, w);
        s.state = Impl::SlotState::Free;
        return false;
    }
    s.frame_id = frame_id;
    s.keyframe = keyframe;
    s.with_aux = m.avc444 && m.aux_on;
    s.refine = false;
    s.capture_ns = capture_ns;
    s.copy_ns = copy_ns;
    m.refine_slot = s.with_aux || !m.avc444 ? -1 : static_cast<int>(&s - m.slots.data());
    {
        std::lock_guard lk(m.mx);
        s.state = Impl::SlotState::Encoding;
        m.queue.push_back(static_cast<int>(&s - m.slots.data()));
    }
    m.cv.notify_all();
    return true;
}

bool SoftwareGlEncoder::refine(uint32_t frame_id, uint64_t copy_ns)
{
    Impl& m = *impl_;
    if (!m.avc444 || m.refine_slot < 0)
        return false;
    Impl::Slot& s = m.slots[static_cast<size_t>(m.refine_slot)];
    m.refine_slot = -1;
    {
        // its views stay in the buffer until the next copy_in() into it,
        // which waits for this one to be read
        std::unique_lock lk(m.mx);
        m.cv.wait(lk, [&] { return s.state == Impl::SlotState::Free; });
        s.state = Impl::SlotState::Encoding;
        s.frame_id = frame_id;
        s.keyframe = false;
        s.with_aux = true;
        s.refine = true;
        s.copy_ns = copy_ns;
        m.queue.push_back(static_cast<int>(&s - m.slots.data()));
    }
    m.cv.notify_all();
    return true;
}

}  // namespace urdp
