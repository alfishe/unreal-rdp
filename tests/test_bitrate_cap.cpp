// SPDX-License-Identifier: GPL-3.0-or-later
// The bitrate cap (EncoderConfig::max_bitrate, the server's balancing) through
// each real encoder (NVENC, x264, OpenH264), each checked where it is:
//
// - a picture that changes everywhere every frame (grain, what constant QP
//   codes at many times the cap) stays near the cap, after the first
//   picture (an IDR, which may take more);
// - a picture with little change costs at the cap what it costs at the
//   constant QP: the QP is the floor, nothing is coded finer, nothing
//   coarser while under the cap.
//
// Needs a GPU (EGL); skips (77) without one or without any encoder.
#define GL_GLEXT_PROTOTYPES 1
#include <GL/gl.h>
#include <GL/glext.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <tuple>
#include <vector>

#include "capture/egl_context.h"
#include "check.h"
#include "encode/encoder_factory.h"
#include "encode/nvenc_gl.h"
#include "encode/software_gl.h"

using namespace urdp;

namespace {

constexpr int kSkip = 77;
constexpr int kW = 640, kH = 368, kFps = 60, kFrames = 90;
constexpr uint32_t kCap = 4'000'000;  // bit/s; noise at QP 23: tens of Mbit/s

struct Fb
{
    GLuint tex = 0, fbo = 0;
    Fb(int w, int h, const std::vector<uint8_t>& rgba)
    {
        glGenTextures(1, &tex);
        glBindTexture(GL_TEXTURE_2D, tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
        glBindTexture(GL_TEXTURE_2D, 0);
        glGenFramebuffers(1, &fbo);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo);
        glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    }
    ~Fb()
    {
        glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
        glDeleteFramebuffers(1, &fbo);
        glDeleteTextures(1, &tex);
    }
};

struct Collector
{
    std::mutex mx;
    std::condition_variable cv;
    std::vector<size_t> bytes;
    PictureSink sink()
    {
        return [this](EncodedPicture&& p) {
            std::lock_guard lk(mx);
            bytes.push_back(p.data.size() + p.aux.size());
            cv.notify_all();
        };
    }
    bool wait(size_t n)
    {
        std::unique_lock lk(mx);
        return cv.wait_for(lk, std::chrono::seconds(30), [&] { return bytes.size() >= n; });
    }
};

// frame f: grain everywhere, or a calm picture (gradient) with a small
// moving square
std::vector<uint8_t> picture(bool noise, int f)
{
    std::vector<uint8_t> rgba(static_cast<size_t>(kW) * kH * 4);
    uint32_t r = 0x9e3779b9u * static_cast<uint32_t>(f + 1);
    for (int y = 0; y < kH; y++)
        for (int x = 0; x < kW; x++) {
            uint8_t* p = &rgba[(static_cast<size_t>(y) * kW + x) * 4];
            if (noise) {
                // grain on a gradient: new every frame, gone at a coarse QP
                r ^= r << 13, r ^= r >> 17, r ^= r << 5;
                const int g = static_cast<int>(r & 31) - 16;
                p[0] = static_cast<uint8_t>(std::clamp(x * 255 / kW + g, 0, 255));
                p[1] = static_cast<uint8_t>(std::clamp(y * 255 / kH + g, 0, 255));
                p[2] = static_cast<uint8_t>(std::clamp(96 + g, 0, 255));
            } else {
                const bool sq = x >= 40 + 4 * f && x < 72 + 4 * f && y >= 100 && y < 132;
                p[0] = sq ? 255 : static_cast<uint8_t>(x * 255 / kW);
                p[1] = sq ? 255 : static_cast<uint8_t>(y * 255 / kH);
                p[2] = 96;
            }
            p[3] = 255;
        }
    return rgba;
}

// bytes of each picture of the sequence; empty if the encoder is not there
std::vector<size_t> encode(EncoderConfig::Backend b, bool noise, uint32_t cap)
{
    EncoderConfig cfg;
    cfg.width = kW;
    cfg.height = kH;
    cfg.qp = 23;
    cfg.depth = 1;
    cfg.backend = b;
    cfg.max_bitrate = cap;
    cfg.fps = kFps;
    Collector c;
    {
        auto enc = create_encoder(cfg, c.sink());
        if (!enc)
            return {};
        for (int f = 0; f < kFrames; f++) {
            Fb fb(kW, kH, picture(noise, f));
            CHECK(enc->copy_in(0, 0));
            glFlush();
            CHECK(enc->encode(static_cast<uint32_t>(f), 0, 0, f == 0));
        }
        CHECK(c.wait(kFrames));
    }
    return c.bytes;
}

// bit/s of the pictures after the first, at kFps
double rate(const std::vector<size_t>& b)
{
    double bits = 0;
    for (size_t i = 1; i < b.size(); i++)
        bits += 8.0 * static_cast<double>(b[i]);
    return b.size() > 1 ? bits * kFps / static_cast<double>(b.size() - 1) : 0;
}

void test_backend(EncoderConfig::Backend b, const char* what)
{
    const auto free_noise = encode(b, true, 0);
    if (free_noise.empty()) {
        std::printf("%s: not here, not checked\n", what);
        return;
    }
    const auto capped_noise = encode(b, true, kCap);
    const auto free_calm = encode(b, false, 0);
    const auto capped_calm = encode(b, false, kCap);
    const double fn = rate(free_noise), cn = rate(capped_noise), fc = rate(free_calm), cc = rate(capped_calm);
    std::printf("%s: noise %.1f -> %.1f Mbit/s (cap %.1f), calm %.2f -> %.2f Mbit/s\n", what, fn / 1e6, cn / 1e6,
                kCap / 1e6, fc / 1e6, cc / 1e6);
    CHECK(fn > 3.0 * kCap);   // the content does need the cap
    CHECK(cn < 1.25 * kCap);  // and is held to it...
    CHECK(cn > 0.75 * kCap);  // ...without wasting it
    CHECK(fc < 0.5 * kCap);   // under the cap...
    // ...as at constant QP: never coarser (OpenH264 at constant QP with
    // many slices takes three times what its rate control does at the same
    // QP, so only not more)
    CHECK(cc < 1.25 * fc);
    CHECK(cc > 0.8 * fc || b == EncoderConfig::Backend::OpenH264);
}

}  // namespace

int main()
{
    const char* node = std::getenv("URDP_RENDER_NODE");
    EglContext egl;
    if (!egl.init(node ? std::string(node) : urdp::default_render_node()) || !egl.make_current()) {
        std::printf("skipped: no GPU\n");
        return kSkip;
    }
    const bool any = software_caps(SoftwareKind::Mpp).available || x264_available() || openh264_available() ||
                     NvencGlEncoder::create([] {
                         EncoderConfig c;
                         c.width = 64;
                         c.height = 64;
                         return c;
                     }(), [](EncodedPicture&&) {}) != nullptr;
    if (!any) {
        std::printf("skipped: no encoder\n");
        return kSkip;
    }
    for (auto [b, what] : {std::tuple{EncoderConfig::Backend::Nvenc, "NVENC"},
                           std::tuple{EncoderConfig::Backend::Mpp, "MPP"},
                           std::tuple{EncoderConfig::Backend::X264, "x264"},
                           std::tuple{EncoderConfig::Backend::OpenH264, "OpenH264"}})
        test_backend(b, what);
    return test_result();
}
