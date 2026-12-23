// SPDX-License-Identifier: GPL-3.0-or-later
// AVC444 on the GPU and through the real encoder:
//
// - the split shader (encode/avc444_split_gl.h) draws exactly the views
//   the CPU reference (encode/avc444_layout.h) makes of the same pixels, for
//   both versions, at a band size that is not a multiple of 16 (its last
//   column and row repeated) and with rows of another band around it;
// - every encoder with AVC444 (NvencGlEncoder; SoftwareGlEncoder with x264
//   and with OpenH264) gives one H.264 stream, the main view of each
//   frame and then its auxiliary one, which one ffmpeg decoder takes as a
//   whole (as standard clients do: two independent streams in one decoder
//   are garbage); the two views combined (with the reverse filter, as
//   clients do) are far closer to the source than the main view alone
//   (AVC420's chroma), and each view is predicted from its own last
//   picture (small P pictures, not one intra picture after the other), also
//   with the views apart (avc444_split: Main, then Aux);
// - adaptive AVC444 (Avc444Motion): frames without the auxiliary view
//   (AVC420 frames of the stream) and that view of the last one after them
//   (refine(), Part::Refine), also after an IDR without it (NVENC: then an
//   intra picture), decode in one decoder to the full colour picture;
//   refine() has nothing to do after a frame with the view or after a
//   copy_in().
//
// Needs a GPU (EGL) and ffmpeg, and NVENC or libx264 (164 or 165) or
// libopenh264 (.8 or .7) (each encoder checked where it is); skips (77) without
// them.
#define GL_GLEXT_PROTOTYPES 1
#include <GL/gl.h>
#include <GL/glext.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "avc444_pattern.h"
#include "capture/egl_context.h"
#include "check.h"
#include "encode/avc444_layout.h"
#include "encode/avc444_split_gl.h"
#include "encode/nvenc_gl.h"
#include "encode/software_gl.h"

using namespace urdp;

namespace {

constexpr int kSkip = 77;
constexpr int kW = 1000, kH = 120;   // the band: neither a multiple of 16
constexpr int kAW = 1008, kAH = 128;  // aligned
// where the band is in the framebuffer: a tile, not at its left edge
constexpr int kSrcX = 40, kSrcY = 24, kFbW = kW + 80, kFbH = kH + 48;

// the framebuffer: the pattern in the band, frame f; another colour around
std::vector<uint8_t> framebuffer(uint32_t f)
{
    std::vector<uint8_t> rgba(static_cast<size_t>(kFbW) * kFbH * 4);
    for (int y = 0; y < kFbH; y++)
        for (int x = 0; x < kFbW; x++) {
            uint8_t* px = &rgba[(static_cast<size_t>(y) * kFbW + x) * 4];
            if (y >= kSrcY && y < kSrcY + kH && x >= kSrcX && x < kSrcX + kW)
                avc444_pattern_rgb(static_cast<uint32_t>(x - kSrcX), static_cast<uint32_t>(y - kSrcY), f, px);
            else
                px[0] = 255, px[1] = 0, px[2] = 255;
            px[3] = 255;
        }
    return rgba;
}

// as the shader converts: full range BT.709 in 16 bit fixed point
void to_yuv(const uint8_t* c, uint8_t out[3])
{
    const int r = c[0], g = c[1], b = c[2];
    auto q = [](int v) { return static_cast<uint8_t>(std::clamp(v >> 16, 0, 255)); };
    out[0] = q(13933 * r + 46871 * g + 4732 * b + 32768);
    out[1] = q(-7509 * r - 25259 * g + 32768 * b + (128 << 16) + 32768);
    out[2] = q(32768 * r - 29763 * g - 3005 * b + (128 << 16) + 32768);
}

// the band in 4:4:4 at the aligned size, edges repeated
std::vector<uint8_t> yuv444(const std::vector<uint8_t>& rgba)
{
    std::vector<uint8_t> p(static_cast<size_t>(kAW) * kAH * 3);
    for (int y = 0; y < kAH; y++)
        for (int x = 0; x < kAW; x++) {
            const int sx = std::min(x, kW - 1) + kSrcX, sy = std::min(y, kH - 1) + kSrcY;
            uint8_t v[3];
            to_yuv(&rgba[(static_cast<size_t>(sy) * kFbW + sx) * 4], v);
            for (int i = 0; i < 3; i++)
                p[(static_cast<size_t>(i) * kAH + y) * kAW + x] = v[i];
        }
    return p;
}

ConstPlanes planes444(const std::vector<uint8_t>& p)
{
    ConstPlanes c;
    for (int i = 0; i < 3; i++)
        c.p[i] = p.data() + static_cast<size_t>(i) * kAW * kAH, c.stride[i] = kAW;
    return c;
}

// I420 planes in one buffer (as ffmpeg writes them) and NV12 from them
struct I420
{
    std::vector<uint8_t> b = std::vector<uint8_t>(static_cast<size_t>(kAW) * kAH * 3 / 2);
    Planes planes()
    {
        Planes p;
        p.p[0] = b.data(), p.stride[0] = kAW;
        p.p[1] = b.data() + kAW * kAH, p.stride[1] = kAW / 2;
        p.p[2] = p.p[1] + kAW * kAH / 4, p.stride[2] = kAW / 2;
        return p;
    }
    std::vector<uint8_t> nv12() const
    {
        std::vector<uint8_t> n(b.begin(), b.begin() + kAW * kAH);
        const uint8_t* u = b.data() + kAW * kAH;
        const uint8_t* v = u + kAW * kAH / 4;
        for (int i = 0; i < kAW * kAH / 4; i++)
            n.push_back(u[i]), n.push_back(v[i]);
        return n;
    }
};

GLuint upload(const std::vector<uint8_t>& rgba)
{
    GLuint tex = 0;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    // default sampling state, incomplete for sampling, as imported buffers are
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, kFbW, kFbH, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
    glBindTexture(GL_TEXTURE_2D, 0);
    return tex;
}

GLuint view_texture()
{
    GLuint t = 0;
    glGenTextures(1, &t);
    glBindTexture(GL_TEXTURE_RECTANGLE, t);
    glTexStorage2D(GL_TEXTURE_RECTANGLE, 1, GL_R8, kAW, kAH * 3 / 2);
    glBindTexture(GL_TEXTURE_RECTANGLE, 0);
    return t;
}

// the views as imported buffers have them: the same bytes, four a texel
GLuint packed_texture()
{
    GLuint t = 0;
    glGenTextures(1, &t);
    glBindTexture(GL_TEXTURE_2D, t);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, kAW / 4, kAH * 3 / 2);
    glBindTexture(GL_TEXTURE_2D, 0);
    return t;
}

void test_split(bool packed)
{
    const GLenum target = packed ? GL_TEXTURE_2D : GL_TEXTURE_RECTANGLE;
    const GLenum format = packed ? GL_RGBA : GL_RED;
    const int tex_w = packed ? kAW / 4 : kAW;
    auto read = [&](GLuint t) {
        std::vector<uint8_t> v(static_cast<size_t>(kAW) * kAH * 3 / 2);
        glBindTexture(target, t);
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glGetTexImage(target, 0, format, GL_UNSIGNED_BYTE, v.data());
        glBindTexture(target, 0);
        return v;
    };
    Avc444SplitGl split;
    CHECK(split.init(packed));
    const auto rgba = framebuffer(3);
    const GLuint src = upload(rgba);
    const GLuint mt = packed ? packed_texture() : view_texture(), at = packed ? packed_texture() : view_texture();
    const auto src444 = yuv444(rgba);
    const std::vector<uint8_t> poison(static_cast<size_t>(kAW) * kAH * 3 / 2, 0x77);
    for (Avc444Version v : {Avc444Version::V1, Avc444Version::V2}) {
        // every byte written: what was there before must not show
        for (GLuint t : {mt, at}) {
            glBindTexture(target, t);
            glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
            glTexSubImage2D(target, 0, 0, 0, tex_w, kAH * 3 / 2, format, GL_UNSIGNED_BYTE, poison.data());
        }
        glBindTexture(target, 0);
        CHECK(split.split(v, src, kSrcX, kSrcY, kW, kH, mt, at, kAW, kAH));
        glFinish();
        const auto gm = read(mt), ga = read(at);
        I420 rm, ra;
        avc444_split(v, planes444(src444), kAW, kAH, rm.planes(), ra.planes());
        const auto wm = rm.nv12(), wa = ra.nv12();
        int off_m = 0, off_a = 0, worst = 0;
        for (size_t i = 0; i < wm.size(); i++) {
            off_m += gm[i] != wm[i];
            off_a += ga[i] != wa[i];
            worst = std::max({worst, std::abs(gm[i] - wm[i]), std::abs(ga[i] - wa[i])});
            if ((gm[i] != wm[i] || ga[i] != wa[i]) && std::getenv("URDP_SPLIT_DIFF"))
                std::printf("  at %zu (row %zu, col %zu): main %d/%d aux %d/%d\n", i, i / kAW, i % kAW, gm[i], wm[i],
                            ga[i], wa[i]);
        }
        std::printf("split v%d%s: main %d, aux %d bytes differ (worst %d)\n", v == Avc444Version::V1 ? 1 : 2,
                    packed ? " packed" : "", off_m, off_a, worst);
        CHECK_EQ(off_m, 0);
        CHECK_EQ(off_a, 0);
    }
    glDeleteTextures(1, &mt);
    glDeleteTextures(1, &at);
    glDeleteTextures(1, &src);
}

// GPU time of a split at the size of a 4K desktop's band (half of 3840x2160
// in two bands), for the record: printed, not checked
void bench_split()
{
    constexpr int bw = 3840, bh = 1080, aw = 3840, ah = 1088;
    Avc444SplitGl split;
    CHECK(split.init());
    std::vector<uint8_t> rgba(static_cast<size_t>(bw) * bh * 4);
    for (size_t i = 0; i < rgba.size(); i++)
        rgba[i] = static_cast<uint8_t>(i * 2654435761u >> 24);
    GLuint src = 0;
    glGenTextures(1, &src);
    glBindTexture(GL_TEXTURE_2D, src);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, bw, bh, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
    glBindTexture(GL_TEXTURE_2D, 0);
    GLuint tex[2];
    glGenTextures(2, tex);
    for (GLuint t : tex) {
        glBindTexture(GL_TEXTURE_RECTANGLE, t);
        glTexStorage2D(GL_TEXTURE_RECTANGLE, 1, GL_R8, aw, ah * 3 / 2);
    }
    glBindTexture(GL_TEXTURE_RECTANGLE, 0);
    GLuint q = 0;
    glGenQueries(1, &q);
    for (Avc444Version v : {Avc444Version::V1, Avc444Version::V2}) {
        constexpr int kRuns = 50;
        GLuint64 total = 0;
        for (int i = 0; i < kRuns + 5; i++) {
            glBeginQuery(GL_TIME_ELAPSED, q);
            CHECK(split.split(v, src, 0, 0, bw, bh, tex[0], tex[1], aw, ah));
            glEndQuery(GL_TIME_ELAPSED);
            GLuint64 ns = 0;
            glGetQueryObjectui64v(q, GL_QUERY_RESULT, &ns);
            if (i >= 5)  // after warming up
                total += ns;
        }
        std::printf("split v%d of a %dx%d band: %.3f ms on the GPU\n", v == Avc444Version::V1 ? 1 : 2, bw, bh,
                    static_cast<double>(total) / kRuns / 1e6);
    }
    glDeleteQueries(1, &q);
    glDeleteTextures(2, tex);
    glDeleteTextures(1, &src);
}

std::string run(const std::string& cmd)
{
    std::string out;
    FILE* p = popen(cmd.c_str(), "r");
    if (!p)
        return out;
    char buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, p)) > 0)
        out.append(buf, n);
    pclose(p);
    return out;
}

bool write(const std::string& file, const std::vector<uint8_t>& d)
{
    FILE* f = std::fopen(file.c_str(), "wb");
    if (!f)
        return false;
    std::fwrite(d.data(), 1, d.size(), f);
    std::fclose(f);
    return true;
}

// an encoder under test: how to make one, its name for files and output;
// nvenc: NVENC's reference scheme, which MPP shares (long-term references: the
// auxiliary view's last picture kept however long ago); own_view: each view
// predicts from its own last picture (OpenH264 only from the picture just
// before, the other view's: its pictures are mostly intra, valid but big)
struct Kind
{
    const char* name;
    bool nvenc;
    bool own_view;
    // the auxiliary view without a picture of its own starts intra (NVENC);
    // else predicted from the main one (MPP)
    bool intra_start;
    std::function<std::unique_ptr<Encoder>(const EncoderConfig&, PictureSink)> make;
};

double psnr(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b, size_t from, size_t n)
{
    double se = 0;
    for (size_t i = from; i < from + n; i++)
        se += (a[i] - b[i]) * (a[i] - b[i]);
    return se == 0 ? 99 : 10 * std::log10(255.0 * 255.0 * static_cast<double>(n) / se);
}

// frames of the pattern through the encoder (AVC444 of version v),
// scrolling or still (its first frame each time); false if it cannot be made
bool test_encode(const Kind& k, Avc444Version v, int frames, bool split, bool still = false)
{
    auto frame = [&](int f) { return framebuffer(still ? 0u : static_cast<uint32_t>(f)); };
    std::mutex mx;
    std::condition_variable cv;
    std::vector<uint8_t> stream;
    std::vector<size_t> main_size, aux_size;
    int done = 0, with_aux = 0, order_errors = 0;
    using Part = EncodedPicture::Part;
    Part last = Part::Aux;
    EncoderConfig cfg;
    cfg.width = kW;
    cfg.height = kH;
    cfg.qp = 22;
    cfg.avc444 = v == Avc444Version::V2 ? EncoderConfig::Avc444::V2 : EncoderConfig::Avc444::V1;
    cfg.avc444_split = split;
    GLuint fbo = 0;
    glGenFramebuffers(1, &fbo);
    {
        auto enc = k.make(cfg, [&](EncodedPicture&& p) {
            std::lock_guard lk(mx);
            // split: Main (the main view alone), then Aux (the auxiliary one
            // alone) of each frame; else All with both
            const Part want = !split ? Part::All : last == Part::Main ? Part::Aux : Part::Main;
            order_errors += p.part != want || (p.part == Part::Aux) != p.data.empty() ||
                            (p.part == Part::Main) != p.aux.empty();
            last = p.part;
            stream.insert(stream.end(), p.data.begin(), p.data.end());
            stream.insert(stream.end(), p.aux.begin(), p.aux.end());
            if (!p.data.empty())
                main_size.push_back(p.data.size());
            if (!p.aux.empty())
                aux_size.push_back(p.aux.size());
            with_aux += !p.aux.empty() && p.aux_v2 == (v == Avc444Version::V2);
            done += p.part != Part::Main;  // the frame is complete
            cv.notify_all();
        });
        if (!enc) {
            glDeleteFramebuffers(1, &fbo);
            return false;
        }
        CHECK(enc->avc444());
        enc->set_aux(true);
        for (int f = 0; f < frames; f++) {
            const GLuint src = upload(frame(f));
            glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo);
            glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, src, 0);
            CHECK(enc->copy_in(kSrcX, kSrcY));
            glFinish();
            CHECK(enc->encode(static_cast<uint32_t>(f + 1), 0, 0, f == 0));
            CHECK(enc->encode_aux());
            std::unique_lock lk(mx);
            CHECK(cv.wait_for(lk, std::chrono::seconds(10), [&] { return done == f + 1; }));
            lk.unlock();
            glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
            glDeleteTextures(1, &src);
        }
    }
    glDeleteFramebuffers(1, &fbo);
    CHECK_EQ(with_aux, frames);
    CHECK_EQ(order_errors, 0);
    const std::string name = v == Avc444Version::V2 ? "v2" : "v1";
    const std::string file = std::string(k.name) + "_avc444_" + name + (split ? "_split" : "") + (still ? "_still" : "") + ".h264";
    CHECK(write(file, stream));
    // one decoder for the whole stream: main, aux, main, aux...
    const std::string d = run("ffmpeg -v error -f h264 -i " + file + " -fps_mode passthrough -f rawvideo - 2>/dev/null");
    const size_t fsz = static_cast<size_t>(kAW) * kAH * 3 / 2;
    CHECK_EQ(d.size(), fsz * 2 * static_cast<size_t>(frames));
    if (d.size() != fsz * 2 * static_cast<size_t>(frames))
        return true;
    double p444 = 0, p420 = 0;
    for (int f = 0; f < frames; f++) {
        I420 m, a;
        const auto at = d.begin() + static_cast<long>(fsz) * 2 * f;
        std::copy(at, at + static_cast<long>(fsz), m.b.begin());
        std::copy(at + static_cast<long>(fsz), at + static_cast<long>(fsz) * 2, a.b.begin());
        std::vector<uint8_t> out(static_cast<size_t>(kAW) * kAH * 3), alone(out.size());
        Planes o;
        for (int i = 0; i < 3; i++)
            o.p[i] = out.data() + static_cast<size_t>(i) * kAW * kAH, o.stride[i] = kAW;
        avc444_combine(v, m.planes(), a.planes(), kAW, kAH, true, o);
        // the main view alone, its chroma repeated over each 2x2
        const Planes mp = m.planes();
        for (int y = 0; y < kAH; y++)
            for (int x = 0; x < kAW; x++) {
                alone[static_cast<size_t>(y) * kAW + x] = mp.p[0][y * kAW + x];
                for (int i = 1; i < 3; i++)
                    alone[(static_cast<size_t>(i) * kAH + y) * kAW + x] = mp.p[i][(y / 2) * (kAW / 2) + x / 2];
            }
        const auto src = yuv444(frame(f));
        const size_t plane = static_cast<size_t>(kAW) * kAH;
        p444 += psnr(out, src, plane, 2 * plane) / frames;
        p420 += psnr(alone, src, plane, 2 * plane) / frames;
    }
    CHECK(main_size.size() == static_cast<size_t>(frames) && aux_size.size() == main_size.size());
    if (main_size.size() != static_cast<size_t>(frames) || aux_size.size() != main_size.size())
        return true;
    size_t main_p = 0, aux_p = 0;
    for (int f = 1; f < frames; f++)
        main_p += main_size[static_cast<size_t>(f)], aux_p += aux_size[static_cast<size_t>(f)];
    main_p /= static_cast<size_t>(frames - 1);
    aux_p /= static_cast<size_t>(frames - 1);
    std::printf("%s AVC444 %s%s%s, qp 22: main %zu then %zu bytes, aux %zu then %zu bytes a picture; chroma PSNR "
                "AVC444 %.1f dB, AVC420 %.1f dB\n",
                k.name, name.c_str(), split ? " split" : "", still ? " still" : "", main_size[0], main_p, aux_size[0], aux_p, p444, p420);
    CHECK(p444 > 35);
    CHECK(p444 > p420 + 15);
    // a still picture: each view's pictures after the first are predicted
    // from its own last one, almost nothing (from the other view: about as
    // big as an intra picture)
    if (still && k.own_view) {
        CHECK(main_p * 20 < main_size[0]);
        CHECK(aux_p * 20 < aux_size[0]);
    }
    return true;
}

// slice_type % 5 of the first slice in an H.264 picture (0 P, 2 I), -1 if
// there is none
int slice_type(const std::vector<uint8_t>& d)
{
    for (size_t i = 0; i + 4 < d.size(); i++) {
        if (d[i] != 0 || d[i + 1] != 0 || d[i + 2] != 1)
            continue;
        const int nal = d[i + 3] & 0x1f;
        if (nal != 1 && nal != 5)
            continue;
        // the RBSP: without emulation prevention bytes
        std::vector<uint8_t> r;
        for (size_t j = i + 4; j < d.size() && r.size() < 16; j++) {
            if (j >= i + 6 && d[j] == 3 && d[j - 1] == 0 && d[j - 2] == 0)
                continue;
            r.push_back(d[j]);
        }
        size_t bit = 0;
        auto ue = [&]() {
            int zeros = 0;
            while (bit < r.size() * 8 && !((r[bit / 8] >> (7 - bit % 8)) & 1))
                zeros++, bit++;
            bit++;
            uint32_t v = 0;
            for (int k = 0; k < zeros; k++, bit++)
                v = v << 1 | ((r[bit / 8] >> (7 - bit % 8)) & 1);
            return (1u << zeros) - 1 + v;
        };
        ue();  // first_mb_in_slice
        return static_cast<int>(ue() % 5);
    }
    return -1;
}

// combined 4:4:4 of a main and an auxiliary view against frame f's source:
// chroma PSNR
double chroma_psnr(Avc444Version v, I420& m, I420& a, int f)
{
    std::vector<uint8_t> out(static_cast<size_t>(kAW) * kAH * 3);
    Planes o;
    for (int i = 0; i < 3; i++)
        o.p[i] = out.data() + static_cast<size_t>(i) * kAW * kAH, o.stride[i] = kAW;
    avc444_combine(v, m.planes(), a.planes(), kAW, kAH, true, o);
    const size_t plane = static_cast<size_t>(kAW) * kAH;
    return psnr(out, yuv444(framebuffer(static_cast<uint32_t>(f))), plane, 2 * plane);
}

// adaptive AVC444: frame 0 in full colour, 1..4 scrolling without the
// auxiliary view, the view of 4 after (refine), then frame 5 as an IDR
// without it and its view after (an intra picture: the IDR dropped the
// view's reference), then frame 6 in full colour again
void test_adaptive(const Kind& k, Avc444Version v)
{
    std::mutex mx;
    std::condition_variable cv;
    std::vector<uint8_t> stream;
    struct Got
    {
        EncodedPicture::Part part;
        uint32_t id;
        size_t main, aux;
        int aux_type;  // slice_type of the auxiliary view
    };
    std::vector<Got> got;
    EncoderConfig cfg;
    cfg.width = kW;
    cfg.height = kH;
    cfg.qp = 22;
    cfg.avc444 = v == Avc444Version::V2 ? EncoderConfig::Avc444::V2 : EncoderConfig::Avc444::V1;
    GLuint fbo = 0;
    glGenFramebuffers(1, &fbo);
    using Part = EncodedPicture::Part;
    {
        auto enc = k.make(cfg, [&](EncodedPicture&& p) {
            std::lock_guard lk(mx);
            stream.insert(stream.end(), p.data.begin(), p.data.end());
            stream.insert(stream.end(), p.aux.begin(), p.aux.end());
            got.push_back({p.part, p.frame_id, p.data.size(), p.aux.size(), slice_type(p.aux)});
            cv.notify_all();
        });
        CHECK(enc != nullptr);
        if (!enc)
            return;
        uint32_t id = 0;
        auto wait = [&](size_t n) {
            std::unique_lock lk(mx);
            CHECK(cv.wait_for(lk, std::chrono::seconds(10), [&] { return got.size() == n; }));
        };
        auto frame = [&](int f, bool aux, bool key) {
            const GLuint src = upload(framebuffer(static_cast<uint32_t>(f)));
            glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo);
            glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, src, 0);
            CHECK(enc->copy_in(kSrcX, kSrcY));
            glFinish();
            enc->set_aux(aux);
            const size_t n = got.size();
            CHECK(enc->encode(++id, 0, 0, key));
            CHECK(enc->encode_aux());
            wait(n + 1);
            glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
            glDeleteTextures(1, &src);
        };
        auto refine = [&](bool expect) {
            const size_t n = got.size();
            const bool ok = enc->refine(++id, 0);
            CHECK_EQ(ok, expect);
            if (ok)
                wait(n + 1);
            else
                id--;
        };
        frame(0, true, true);
        refine(false);  // it went with its view
        for (int f = 1; f <= 4; f++)
            frame(f, false, false);
        refine(true);
        refine(false);  // done already
        frame(5, false, true);
        refine(true);
        frame(6, true, false);
        refine(false);
        // a copy_in() since the frame without the view: its views are gone
        frame(7, false, false);
        {
            const GLuint src = upload(framebuffer(8));
            glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo);
            glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, src, 0);
            CHECK(enc->copy_in(kSrcX, kSrcY));
            glFinish();
            refine(false);
            enc->set_aux(true);
            const size_t n = got.size();
            CHECK(enc->encode(++id, 0, 0, false));
            CHECK(enc->encode_aux());
            wait(n + 1);
            glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
            glDeleteTextures(1, &src);
        }
    }
    glDeleteFramebuffers(1, &fbo);
    // what came out: (part, main view?, auxiliary view?) per picture, in order
    const std::vector<std::pair<Part, int>> want = {
        {Part::All, 3},  {Part::All, 1},    {Part::All, 1},    {Part::All, 1}, {Part::All, 1},
        {Part::Refine, 2}, {Part::All, 1}, {Part::Refine, 2}, {Part::All, 3}, {Part::All, 1},
        {Part::All, 3},
    };
    CHECK_EQ(got.size(), want.size());
    if (got.size() != want.size())
        return;
    for (size_t i = 0; i < got.size(); i++) {
        const int views = (got[i].main ? 1 : 0) | (got[i].aux ? 2 : 0);
        CHECK(got[i].part == want[i].first);
        CHECK_EQ(views, want[i].second);
        CHECK_EQ(got[i].id, static_cast<uint32_t>(i + 1));
    }
    std::printf("%s adaptive AVC444 %s: aux first %zu, refine after scrolling %zu, refine after an IDR %zu bytes\n",
                k.name, v == Avc444Version::V2 ? "v2" : "v1", got[0].aux, got[5].aux, got[7].aux);
    // the views after their first picture: P pictures of the stream
    if (k.own_view)
        CHECK_EQ(got[8].aux_type, 0);
    if (k.nvenc) {
        // the refine after scrolling refers to the view's last picture
        // (frame 0's, four frames back); the one after the IDR is an intra
        // picture (the IDR dropped that reference), about as big as the
        // first one. The software codecs keep the last two pictures: the
        // view's own is gone after scrolling, their refines are mostly
        // intra blocks (only the decoded colour is checked for them)
        CHECK_EQ(got[0].aux_type, k.intra_start ? 2 : 0);
        CHECK_EQ(got[5].aux_type, 0);
        CHECK_EQ(got[7].aux_type, k.intra_start ? 2 : 0);
        CHECK(got[5].aux * 3 / 2 < got[0].aux);
        CHECK(got[7].aux * 2 > got[0].aux);
    }

    const std::string file = std::string(k.name) + "_avc444_adaptive_" + (v == Avc444Version::V2 ? "v2" : "v1") + ".h264";
    CHECK(write(file, stream));
    const std::string d = run("ffmpeg -v error -f h264 -i " + file + " -fps_mode passthrough -f rawvideo - 2>/dev/null");
    const size_t fsz = static_cast<size_t>(kAW) * kAH * 3 / 2;
    // decoded pictures in stream order: each view one
    size_t pictures = 0;
    for (const auto& g : got)
        pictures += (g.main ? 1 : 0) + (g.aux ? 1 : 0);
    CHECK_EQ(d.size(), fsz * pictures);
    if (d.size() != fsz * pictures)
        return;
    std::vector<I420> pics(pictures);
    for (size_t i = 0; i < pictures; i++)
        std::copy(d.begin() + static_cast<long>(fsz * i), d.begin() + static_cast<long>(fsz * (i + 1)), pics[i].b.begin());
    // the pictures: 0 main f0, 1 aux f0, 2..5 main f1..f4, 6 refine of f4,
    // 7 main f5 (IDR), 8 refine of f5, 9 main f6, 10 aux f6, ...
    const double p0 = chroma_psnr(v, pics[0], pics[1], 0);
    const double p4 = chroma_psnr(v, pics[5], pics[6], 4);
    const double p5 = chroma_psnr(v, pics[7], pics[8], 5);
    const double p6 = chroma_psnr(v, pics[9], pics[10], 6);
    // frame 4 with frame 0's view (what a client shows before the refine)
    const double stale = chroma_psnr(v, pics[5], pics[1], 4);
    std::printf("%s adaptive AVC444 %s: chroma PSNR f0 %.1f, f4 refined %.1f, f5 (IDR) refined %.1f, f6 %.1f; f4 "
                "with f0's view %.1f dB\n",
                k.name, v == Avc444Version::V2 ? "v2" : "v1", p0, p4, p5, p6, stale);
    for (double p : {p0, p4, p5, p6})
        CHECK(p > 35);
    CHECK(p4 > stale + 10);
}

}  // namespace

int main()
{
    if (std::system("ffmpeg -version >/dev/null 2>&1") != 0) {
        std::printf("skipped: no ffmpeg\n");
        return kSkip;
    }
    const char* node = std::getenv("URDP_RENDER_NODE");
    EglContext egl;
    if (!egl.init(node ? std::string(node) : urdp::default_render_node()) || !egl.make_current()) {
        std::printf("skipped: no GPU\n");
        return kSkip;
    }
    test_split(false);
    test_split(true);
    bench_split();
    auto software = [](SoftwareKind sk) {
        return [sk](const EncoderConfig& c, PictureSink sink) -> std::unique_ptr<Encoder> {
            return SoftwareGlEncoder::create(sk, c, std::move(sink));
        };
    };
    const Kind kinds[] = {
        {"nvenc", true, true, true,
         [](const EncoderConfig& c, PictureSink sink) -> std::unique_ptr<Encoder> {
             return NvencGlEncoder::create(c, std::move(sink));
         }},
        {"x264", false, true, false, software(SoftwareKind::X264)},
        {"openh264", false, false, false, software(SoftwareKind::OpenH264)},
#ifdef URDP_MPP
        {"mpp", true, true, false, software(SoftwareKind::Mpp)},
#endif
    };
    const bool have[] = {true, x264_available(), openh264_available(),
#ifdef URDP_MPP
                         mpp_available(),
#endif
    };
    int checked = 0;
    for (size_t i = 0; i < std::size(kinds); i++) {
        const Kind& k = kinds[i];
        const int before = g_failures;
        if (!have[i] || !test_encode(k, Avc444Version::V1, 8, false)) {
            CHECK_EQ(g_failures, before);
            std::printf("%s: not there, not checked\n", k.name);
            continue;
        }
        checked++;
        test_encode(k, Avc444Version::V2, 8, false);
        for (Avc444Version v : {Avc444Version::V1, Avc444Version::V2})
            test_encode(k, v, 8, true);
        for (Avc444Version v : {Avc444Version::V1, Avc444Version::V2})
            test_encode(k, v, 8, false, true);
        for (Avc444Version v : {Avc444Version::V1, Avc444Version::V2})
            test_adaptive(k, v);
    }
    if (!checked) {
        std::printf("skipped: no encoder\n");
        return kSkip;
    }
    return test_result();
}
