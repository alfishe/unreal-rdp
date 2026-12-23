// SPDX-License-Identifier: GPL-3.0-or-later
// The software encoders (SoftwareGlEncoder with x264 and with OpenH264) and
// the encoder choice; each codec's checks run where its library is:
//
// - colours: bars of known colours come out of one ffmpeg decoder, without
//   conversion, as BT.709 full range, tagged so (what RDP clients decode);
// - a moving picture at a band size that is not a multiple of 16, the
//   pictures pipelined (depth 2): every frame comes back once, in order,
//   with its id; an IDR exactly where asked (the first and a keyframe), P
//   pictures between; decoded close to the source (Y and 4:2:0 chroma);
// - create_encoder(): x264 and openh264 give those, with AVC444 if asked
//   (tests/test_avc444_encoders.cpp checks their views); auto gives NVENC
//   where there is one, else x264, else OpenH264.
//
// Needs a GPU (EGL, OpenGL 4.3), ffmpeg and libx264 (164 or 165) or
// libopenh264 (.8 or .7); skips (77) without them.
#define GL_GLEXT_PROTOTYPES 1
#include <GL/gl.h>
#include <GL/glext.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "avc444_pattern.h"
#include "capture/egl_context.h"
#include "check.h"
#include "encode/encoder_factory.h"
#include "encode/nvenc_gl.h"
#include "encode/software_gl.h"

using namespace urdp;

namespace {

constexpr int kSkip = 77;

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

// a framebuffer of w x h RGBA as the compositor's (incomplete for sampling)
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

// full range BT.709, as the shader converts
void to_yuv(const uint8_t* c, int out[3])
{
    const double r = c[0], g = c[1], b = c[2];
    const double y = 0.2126 * r + 0.7152 * g + 0.0722 * b;
    out[0] = static_cast<int>(std::lround(std::clamp(y, 0.0, 255.0)));
    out[1] = static_cast<int>(std::lround(std::clamp(128 + (b - y) / 1.8556, 0.0, 255.0)));
    out[2] = static_cast<int>(std::lround(std::clamp(128 + (r - y) / 1.5748, 0.0, 255.0)));
}

struct Collector
{
    std::mutex mx;
    std::condition_variable cv;
    std::vector<EncodedPicture> got;
    PictureSink sink()
    {
        return [this](EncodedPicture&& p) {
            std::lock_guard lk(mx);
            got.push_back(std::move(p));
            cv.notify_all();
        };
    }
    bool wait(size_t n)
    {
        std::unique_lock lk(mx);
        return cv.wait_for(lk, std::chrono::seconds(10), [&] { return got.size() >= n; });
    }
};

bool has_idr(const std::vector<uint8_t>& d)
{
    for (size_t i = 0; i + 3 < d.size(); i++)
        if (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1 && (d[i + 3] & 0x1f) == 5)
            return true;
    return false;
}

const char* kind_name(SoftwareKind k)
{
    return k == SoftwareKind::X264 ? "x264" : k == SoftwareKind::OpenH264 ? "OpenH264" : "MPP";
}

void test_colours(SoftwareKind kind)
{
    constexpr int kW = 1024, kH = 64, kSrcY = 32, kFbH = kH + 64;
    const char* const colours[] = {"000000", "ffffff", "cacaca", "777777", "00fbfe", "ff0000", "00ff00", "0000ff"};
    auto px = [](const char* hex, int k) { return static_cast<uint8_t>(std::stoi(std::string(hex + 2 * k, 2), nullptr, 16)); };
    std::vector<uint8_t> rgba(static_cast<size_t>(kW) * kFbH * 4);
    for (int y = 0; y < kFbH; y++)
        for (int x = 0; x < kW; x++) {
            const bool band = y >= kSrcY && y < kSrcY + kH;
            const int bar = y < kSrcY + kH / 2 ? x / (kW / 8) : 7 - x / (kW / 8);  // upside down is caught
            const char* c = band ? colours[bar] : "ff00ff";
            for (int k = 0; k < 3; k++)
                rgba[(static_cast<size_t>(y) * kW + x) * 4 + k] = px(c, k);
            rgba[(static_cast<size_t>(y) * kW + x) * 4 + 3] = 255;
        }
    Fb fb(kW, kFbH, rgba);
    Collector c;
    EncoderConfig cfg;
    cfg.width = kW;
    cfg.height = kH;
    cfg.qp = 1;
    {
        auto enc = SoftwareGlEncoder::create(kind, cfg, c.sink());
        CHECK(enc != nullptr);
        if (!enc)
            return;
        CHECK(enc->copy_in(0, kSrcY));
        glFlush();
        CHECK(enc->encode(1, 0, 0, true));
        CHECK(c.wait(1));
    }
    if (c.got.size() != 1)
        return;
    const std::string file = std::string("sw_color_") + kind_name(kind) + ".h264";
    CHECK(write(file, c.got[0].data));
    CHECK(has_idr(c.got[0].data));
    const std::string yuv = run("ffmpeg -v error -f h264 -i " + file + " -f rawvideo -");
    const std::string tags =
        run("ffprobe -v error -show_entries stream=pix_fmt,color_range,color_space -of csv=p=0 " + file);
    std::printf("%s colours: %s", kind_name(kind), tags.c_str());
    // 4:2:0 (yuvj420p or yuv420p), 8 bits: what AVC420 is
    CHECK(tags.find("420p,") != std::string::npos);
    CHECK(tags.find("pc") != std::string::npos && tags.find("bt709") != std::string::npos);
    CHECK_EQ(yuv.size(), static_cast<size_t>(kW * kH * 3 / 2));
    if (yuv.size() != static_cast<size_t>(kW * kH * 3 / 2))
        return;
    const auto* d = reinterpret_cast<const uint8_t*>(yuv.data());
    for (int k = 0; k < 16; k++) {
        const int x = (k % 8) * (kW / 8) + kW / 16;
        const int row = k < 8 ? kH / 4 : kH * 3 / 4;
        const char* colour = colours[k < 8 ? k : 7 - k % 8];
        const uint8_t rgb[3] = {px(colour, 0), px(colour, 1), px(colour, 2)};
        int want[3];
        to_yuv(rgb, want);
        const int got[3] = {d[row * kW + x], d[kW * kH + (row / 2) * (kW / 2) + x / 2],
                            d[kW * kH * 5 / 4 + (row / 2) * (kW / 2) + x / 2]};
        const bool ok = std::abs(got[0] - want[0]) <= 2 && std::abs(got[1] - want[1]) <= 2 &&
                        std::abs(got[2] - want[2]) <= 2;
        if (!ok)
            std::printf("  %s: %d,%d,%d want %d,%d,%d\n", colour, got[0], got[1], got[2], want[0], want[1], want[2]);
        CHECK(ok);
    }
}

double psnr_sum(double se, double n) { return se == 0 ? 99 : 10 * std::log10(255.0 * 255.0 * n / se); }

void test_sequence(SoftwareKind kind)
{
    constexpr int kW = 1000, kH = 120, kAW = 1008, kAH = 128, kSrcY = 24, kFbH = kH + 48, kFrames = 12, kKey = 6;
    auto framebuffer = [&](uint32_t f) {
        std::vector<uint8_t> rgba(static_cast<size_t>(kW) * kFbH * 4);
        for (int y = 0; y < kFbH; y++)
            for (int x = 0; x < kW; x++) {
                uint8_t* p = &rgba[(static_cast<size_t>(y) * kW + x) * 4];
                if (y >= kSrcY && y < kSrcY + kH)
                    avc444_pattern_rgb(static_cast<uint32_t>(x), static_cast<uint32_t>(y - kSrcY), f, p);
                else
                    p[0] = 255, p[1] = 0, p[2] = 255;
                p[3] = 255;
            }
        return rgba;
    };
    Collector c;
    EncoderConfig cfg;
    cfg.width = kW;
    cfg.height = kH;
    cfg.qp = 18;
    cfg.depth = 2;
    {
        auto enc = SoftwareGlEncoder::create(kind, cfg, c.sink());
        CHECK(enc != nullptr);
        if (!enc)
            return;
        CHECK(!enc->avc444());
        CHECK(std::string(enc->name()).find(kind_name(kind)) != std::string::npos);
        for (int f = 0; f < kFrames; f++) {
            if (f == 3) {
                // copies never encoded (another band's failed), more than
                // there are inputs: none is lost, none of them comes out
                Fb junk(kW, kFbH, framebuffer(99));
                alarm(20);  // it used to wait for a free input forever
                for (int i = 0; i < 8; i++)
                    CHECK(enc->copy_in(0, kSrcY));
                alarm(0);
            }
            Fb fb(kW, kFbH, framebuffer(static_cast<uint32_t>(f)));
            CHECK(enc->copy_in(0, kSrcY));  // waits for a free input: at most two at once
            glFlush();
            CHECK(enc->encode(static_cast<uint32_t>(100 + f), 7, 9, f == 0 || f == kKey));
        }
        CHECK(c.wait(kFrames));
    }
    CHECK_EQ(c.got.size(), static_cast<size_t>(kFrames));
    if (c.got.size() != static_cast<size_t>(kFrames))
        return;
    std::vector<uint8_t> stream;
    for (int f = 0; f < kFrames; f++) {
        const EncodedPicture& p = c.got[static_cast<size_t>(f)];
        CHECK_EQ(p.frame_id, static_cast<uint32_t>(100 + f));
        CHECK_EQ(p.keyframe, f == 0 || f == kKey);
        CHECK_EQ(has_idr(p.data), f == 0 || f == kKey);
        CHECK(p.aux.empty() && p.part == EncodedPicture::Part::All);
        CHECK(p.capture_ns == 7 && p.copy_ns == 9 && p.done_ns > 0);
        stream.insert(stream.end(), p.data.begin(), p.data.end());
    }
    const std::string file = std::string("sw_seq_") + kind_name(kind) + ".h264";
    CHECK(write(file, stream));
    const std::string d = run("ffmpeg -v error -f h264 -i " + file + " -fps_mode passthrough -f rawvideo - 2>/dev/null");
    const size_t fsz = static_cast<size_t>(kAW) * kAH * 3 / 2;
    CHECK_EQ(d.size(), fsz * kFrames);
    if (d.size() != fsz * kFrames)
        return;
    double worst_y = 99, worst_c = 99;
    for (int f = 0; f < kFrames; f++) {
        const auto* p = reinterpret_cast<const uint8_t*>(d.data()) + fsz * static_cast<size_t>(f);
        const auto rgba = framebuffer(static_cast<uint32_t>(f));
        double sy = 0, sc = 0;
        for (int y = 0; y < kH; y++)
            for (int x = 0; x < kW; x++) {
                int v[3];
                to_yuv(&rgba[(static_cast<size_t>(y + kSrcY) * kW + x) * 4], v);
                sy += (p[y * kAW + x] - v[0]) * (p[y * kAW + x] - v[0]);
            }
        // chroma: against the 2x2 average (what 4:2:0 keeps)
        for (int y = 0; y < kH / 2; y++)
            for (int x = 0; x < kW / 2; x++) {
                int s[3] = {0, 0, 0};
                for (int k = 0; k < 4; k++) {
                    int v[3];
                    to_yuv(&rgba[(static_cast<size_t>(2 * y + k / 2 + kSrcY) * kW + 2 * x + k % 2) * 4], v);
                    s[1] += v[1], s[2] += v[2];
                }
                // ffmpeg writes I420: the U plane, then the V plane
                const int du = p[kAW * kAH + y * (kAW / 2) + x] - (s[1] + 2) / 4;
                const int dv = p[kAW * kAH * 5 / 4 + y * (kAW / 2) + x] - (s[2] + 2) / 4;
                sc += du * du + dv * dv;
            }
        worst_y = std::min(worst_y, psnr_sum(sy, static_cast<double>(kW) * kH));
        worst_c = std::min(worst_c, psnr_sum(sc, static_cast<double>(kW) * kH / 2));
    }
    std::printf("%s sequence, qp 18: worst frame Y %.1f dB, 4:2:0 chroma %.1f dB\n", kind_name(kind), worst_y, worst_c);
    CHECK(worst_y > 35);
    CHECK(worst_c > 35);
}

bool named(const std::unique_ptr<Encoder>& e, const char* what)
{
    return e && std::string(e->name()).find(what) != std::string::npos;
}

// The limits the tiles are cut by are the encoders' real ones: at each
// limit an encoder is made, one step (16 pixels) past it none is. Auto's
// limits are within every backend's; URDP_TEST_ENCODER_CAPS narrows them.
void test_caps()
{
    EncoderConfig cfg;
    cfg.sw_threads = 2;
    auto codec = [&](SoftwareKind k, int w, int h) {
        return k == SoftwareKind::X264 ? make_x264(cfg, w, h) != nullptr : make_openh264(cfg, w, h) != nullptr;
    };
    for (SoftwareKind k : {SoftwareKind::X264, SoftwareKind::OpenH264}) {
        const EncoderCaps c = software_caps(k);
        if (!c.available)
            continue;
        if (c.max_width) {
            CHECK(codec(k, c.max_width, 16));
            CHECK(!codec(k, c.max_width + 16, 16));
        }
        if (c.max_height) {
            CHECK(codec(k, 16, c.max_height));
            CHECK(!codec(k, 16, c.max_height + 16));
        }
        if (c.max_macroblocks) {
            // as wide as a frame of that many macroblocks 72 rows high
            const int w = c.max_macroblocks / 72 * 16;
            CHECK(codec(k, w, 72 * 16));
            CHECK(!codec(k, w, 73 * 16));
        }
        std::printf("%s limits: %dx%d, %d macroblocks\n", kind_name(k), c.max_width, c.max_height,
                    c.max_macroblocks);
    }
    const EncoderCaps nv = NvencGlEncoder::caps();
    if (nv.available) {
        CHECK(nv.max_width >= 1920 && nv.max_height >= 1080 && nv.max_macroblocks >= 120 * 68);
        auto nvenc = [&](int w, int h) {
            EncoderConfig e;
            e.width = w;
            e.height = h;
            return NvencGlEncoder::create(e, [](EncodedPicture&&) {}) != nullptr;
        };
        // the other side at the smallest it takes (in 16 pixel steps, as tiles are)
        const int narrow = std::max(64, (nv.min_width + 15) / 16 * 16);
        const int low = std::max(64, (nv.min_height + 15) / 16 * 16);
        CHECK(nvenc(nv.max_width, low));
        CHECK(!nvenc(nv.max_width + 16, low));
        CHECK(nvenc(narrow, nv.max_height));
        CHECK(!nvenc(narrow, nv.max_height + 16));
        // the smallest: taken, one less refused
        CHECK(nv.min_width > 0 && nv.min_height > 0);
        CHECK(nvenc(nv.min_width, nv.min_height));
        CHECK(!nvenc(nv.min_width - 1, low) && !nvenc(narrow, nv.min_height - 1));
        // every NVENC GPU has an engine; drivers since SDK 12 say how many
        CHECK(nv.engines >= 1);
        std::printf("NVENC limits: %dx%d, %d macroblocks, %dx%d at least, %d engine(s)\n", nv.max_width,
                    nv.max_height, nv.max_macroblocks, nv.min_width, nv.min_height, nv.engines);
    } else {
        std::printf("NVENC: none, its limits not checked\n");
    }
    const EncoderCaps any = encoder_caps(EncoderConfig::Backend::Auto);
    CHECK(any.available);
    for (const EncoderCaps& c : {nv, software_caps(SoftwareKind::X264), software_caps(SoftwareKind::OpenH264)}) {
        if (!c.available)
            continue;
        if (c.max_width)
            CHECK(any.max_width && any.max_width <= c.max_width);
        if (c.max_height)
            CHECK(any.max_height && any.max_height <= c.max_height);
        if (c.max_macroblocks)
            CHECK(any.max_macroblocks && any.max_macroblocks <= c.max_macroblocks);
        CHECK(any.min_width >= c.min_width && any.min_height >= c.min_height);
    }
    // software knows no engine count: the bands follow the hardware's where
    // there is one
    CHECK_EQ(software_caps(SoftwareKind::X264).engines, 0);
    const EncoderCaps mpp = software_caps(SoftwareKind::Mpp);
    const int hw_engines = nv.available ? nv.engines : mpp.available ? mpp.engines : 0;
    CHECK_EQ(any.engines, hw_engines);
    setenv("URDP_TEST_ENCODER_CAPS", "1920x1080", 1);
    const EncoderCaps narrow = encoder_caps(EncoderConfig::Backend::Auto);
    unsetenv("URDP_TEST_ENCODER_CAPS");
    CHECK_EQ(narrow.max_width, 1920);
    CHECK_EQ(narrow.max_height, 1080);
    CHECK_EQ(narrow.max_macroblocks, any.max_macroblocks);
    CHECK(narrow.min_width == any.min_width && narrow.min_height == any.min_height);
    CHECK_EQ(narrow.engines, any.engines);
}

void test_factory()
{
    const bool x264 = x264_available(), oh264 = openh264_available();
    // the software encoder auto falls back to
    const char* fallback = x264 ? "x264" : "OpenH264";
    // what auto takes without NVENC
    const bool mpp = software_caps(SoftwareKind::Mpp).available;
    const char* without_nvenc = mpp ? "MPP" : fallback;
    EncoderConfig cfg;
    cfg.width = 640;
    cfg.height = 64;
    cfg.avc444 = EncoderConfig::Avc444::V2;
    Collector c;
    for (auto [b, have, what] : {std::tuple{EncoderConfig::Backend::X264, x264, "x264"},
                                 std::tuple{EncoderConfig::Backend::OpenH264, oh264, "OpenH264"}}) {
        cfg.backend = b;
        auto sw = create_encoder(cfg, c.sink());
        CHECK_EQ(sw != nullptr, have);  // asked for: that one or nothing
        if (sw) {
            CHECK(named(sw, what));
            CHECK(named(sw, "(software)"));
            CHECK(sw->avc444());
        }
        EncoderConfig plain = cfg;
        plain.avc444 = EncoderConfig::Avc444::Off;
        auto sw420 = create_encoder(plain, c.sink());
        CHECK(!sw420 || !sw420->avc444());
    }
    // whether the GPU has NVENC, asked of it directly
    const bool nvenc = NvencGlEncoder::create(cfg, c.sink()) != nullptr;
    cfg.backend = EncoderConfig::Backend::Nvenc;
    auto hw = create_encoder(cfg, c.sink());
    CHECK_EQ(hw != nullptr, nvenc);
    cfg.backend = EncoderConfig::Backend::Auto;
    auto any = create_encoder(cfg, c.sink());
    CHECK(any != nullptr);
    if (hw) {
        // an NVIDIA GPU: auto takes NVENC, with AVC444
        CHECK(named(hw, "NVENC"));
        CHECK(hw->avc444());
        CHECK(named(any, "NVENC"));
    } else {
        CHECK(named(any, without_nvenc));
    }
    std::printf("encoders: nvenc %s, auto %s\n", hw ? hw->name() : "none", any ? any->name() : "none");

    // a band NVENC refuses (8192 x 16: wider than its H.264 limit, lower
    // than its smallest) and the software ones take: auto falls back to
    // x264 (OpenH264 without it), nvenc asked for gives nothing
    EncoderConfig wide;
    wide.width = 8192;
    wide.height = 16;
    if (NvencGlEncoder::create(wide, c.sink()) == nullptr) {
        wide.backend = EncoderConfig::Backend::Nvenc;
        CHECK(create_encoder(wide, c.sink()) == nullptr);
        wide.backend = EncoderConfig::Backend::Auto;
        auto fb = create_encoder(wide, c.sink());
        CHECK(named(fb, fallback));
    } else {
        std::printf("NVENC takes 8192 wide: fallback not checked\n");
    }
    // below MPP's smallest (it crashed there): refused, not tried
    if (mpp) {
        EncoderConfig low;
        low.width = 64;
        low.height = 16;
        low.backend = EncoderConfig::Backend::Mpp;
        CHECK(create_encoder(low, c.sink()) == nullptr);
    }
}

}  // namespace

int main()
{
    if (std::system("ffmpeg -version >/dev/null 2>&1") != 0 || std::system("ffprobe -version >/dev/null 2>&1") != 0) {
        std::printf("skipped: no ffmpeg/ffprobe\n");
        return kSkip;
    }
    const char* node = std::getenv("URDP_RENDER_NODE");
    EglContext egl;
    if (!egl.init(node ? std::string(node) : urdp::default_render_node()) || !egl.make_current()) {
        std::printf("skipped: no GPU\n");
        return kSkip;
    }
    const bool x264 = x264_available(), oh264 = openh264_available();
    if (!x264 && !oh264) {
        std::printf("skipped: neither libx264 nor libopenh264\n");
        return kSkip;
    }
    for (auto [kind, have] : {std::pair{SoftwareKind::X264, x264}, std::pair{SoftwareKind::OpenH264, oh264}}) {
        if (!have) {
            std::printf("%s: no library, not checked\n", kind_name(kind));
            continue;
        }
        test_colours(kind);
        test_sequence(kind);
    }
#ifdef URDP_MPP
    if (mpp_available()) {
        test_colours(SoftwareKind::Mpp);
        test_sequence(SoftwareKind::Mpp);
    }
#endif
    test_factory();
    test_caps();
    return test_result();
}
