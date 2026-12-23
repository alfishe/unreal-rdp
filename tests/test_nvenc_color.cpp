// SPDX-License-Identifier: GPL-3.0-or-later
// The colors of the H.264 stream, through the real encoder: bars of known
// colors go through NvencGlEncoder, ffmpeg decodes the stream without any
// conversion, and each bar's Y, U and V must be those of the formula of the
// mode: BT.709 full range (what RDP clients decode) by default, the driver's
// untagged BT.709 limited range for --h264-color nvenc, which clients show
// washed out (black as 16, white as 235).
// The stream's SPS also gives the picture buffer NVENC allocates: 2
// references (video memory), not the driver's default for the level.
//
// Needs an NVIDIA GPU and ffmpeg/ffprobe; skips (77) without them.
#include <unistd.h>

#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <vector>

#include "capture/egl_context.h"
#include "check.h"
#include "encode/nvenc_gl.h"

using namespace urdp;

namespace {

constexpr int kW = 1024;
constexpr int kH = 64;          // the band
constexpr int kSrcX = 128;      // where the band (a tile) starts in the framebuffer
constexpr int kSrcY = 32;
constexpr int kFbW = kW + 256;  // columns and rows around it: another color
constexpr int kFbH = kH + 64;
const char* const kColors[] = {"000000", "ffffff", "cacaca", "777777", "00fbfe", "ff0000", "00ff00", "0000ff"};
constexpr int kSkip = 77;

struct Yuv
{
    int y, u, v;
};

Yuv expected(const char* hex, EncoderConfig::Color mode)
{
    const double r = std::stoi(std::string(hex, 2), nullptr, 16);
    const double g = std::stoi(std::string(hex + 2, 2), nullptr, 16);
    const double b = std::stoi(std::string(hex + 4, 2), nullptr, 16);
    const bool full = mode == EncoderConfig::Color::Bt709Full;
    const double kr = 0.2126;  // BT.709 both
    const double kb = 0.0722;
    const double y = kr * r + (1 - kr - kb) * g + kb * b;
    const double u = (b - y) / (2 * (1 - kb));
    const double v = (r - y) / (2 * (1 - kr));
    auto clip = [](double x) { return static_cast<int>(std::lround(std::fmin(255.0, std::fmax(0.0, x)))); };
    if (full)
        return {clip(y), clip(128 + u), clip(128 + v)};
    return {clip(16 + y * 219 / 255), clip(128 + u * 224 / 255), clip(128 + v * 224 / 255)};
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

// Encodes the bars in the mode; the stream, or empty without NVENC.
std::vector<uint8_t> encode(EncoderConfig::Color mode)
{
    std::vector<uint8_t> rgba(static_cast<size_t>(kFbW) * kFbH * 4);
    for (int y = 0; y < kFbH; y++)
        for (int x = 0; x < kFbW; x++) {
            uint8_t* px = &rgba[(static_cast<size_t>(y) * kFbW + x) * 4];
            const bool band = y >= kSrcY && y < kSrcY + kH && x >= kSrcX && x < kSrcX + kW;
            // the band's lower half has the bars the other way round: a picture
            // upside down is caught
            const int bx = x - kSrcX;
            const int bar = !band ? 0 : y < kSrcY + kH / 2 ? bx / (kW / 8) : 7 - bx / (kW / 8);
            const char* c = band ? kColors[bar] : "ff00ff";
            for (int k = 0; k < 3; k++)
                px[k] = static_cast<uint8_t>(std::stoi(std::string(c + 2 * k, 2), nullptr, 16));
            px[3] = 255;
        }
    GLuint tex = 0;
    GLuint fbo = 0;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    // a mutable texture with the default sampling state, as the compositor's
    // buffers imported through EGLImage are (one level, minification asking
    // for mipmaps: incomplete for sampling)
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, kFbW, kFbH, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
    glBindTexture(GL_TEXTURE_2D, 0);
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);

    std::mutex mx;
    std::condition_variable cv;
    std::vector<uint8_t> stream;
    bool done = false;
    EncoderConfig cfg;
    cfg.width = kW;
    cfg.height = kH;
    cfg.qp = 1;
    cfg.color = mode;
    {
        auto enc = NvencGlEncoder::create(cfg, [&](EncodedPicture&& p) {
            std::lock_guard lk(mx);
            stream = std::move(p.data);
            done = true;
            cv.notify_all();
        });
        if (enc) {
            // copies never encoded (another band's failed), more than there
            // are inputs: none is lost
            alarm(20);  // it used to wait for a free input forever
            for (int i = 0; i < 16; i++)
                CHECK(enc->copy_in(0, 0));
            alarm(0);
            CHECK(enc->copy_in(kSrcX, kSrcY));
            glFlush();
            CHECK(enc->encode(1, 0, 0, true));
            std::unique_lock lk(mx);
            CHECK(cv.wait_for(lk, std::chrono::seconds(10), [&] { return done; }));
        }
    }
    glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    glDeleteFramebuffers(1, &fbo);
    glDeleteTextures(1, &tex);
    return stream;
}

// max_num_ref_frames of the stream's first SPS (H.264 7.3.2.1.1); -1: none
// or not parsed (scaling matrices, picture order count type 1: NVENC sends
// neither here)
int sps_max_num_ref_frames(const std::vector<uint8_t>& s)
{
    for (size_t i = 0; i + 4 < s.size(); i++) {
        if (s[i] != 0 || s[i + 1] != 0 || s[i + 2] != 1 || (s[i + 3] & 0x1f) != 7)
            continue;
        std::vector<uint8_t> rbsp;  // without the emulation prevention bytes
        for (size_t j = i + 4; j < s.size(); j++) {
            if (j + 2 < s.size() && s[j] == 0 && s[j + 1] == 0 && s[j + 2] == 1)
                break;
            if (j >= i + 6 && s[j] == 3 && s[j - 1] == 0 && s[j - 2] == 0)
                continue;
            rbsp.push_back(s[j]);
        }
        size_t bit = 0;
        auto u = [&](int n) {
            uint32_t v = 0;
            for (int k = 0; k < n; k++, bit++)
                v = v << 1 | (bit / 8 < rbsp.size() ? (rbsp[bit / 8] >> (7 - bit % 8)) & 1 : 0);
            return v;
        };
        auto ue = [&] {
            int zeros = 0;
            while (u(1) == 0 && zeros < 32)
                zeros++;
            return (1u << zeros) - 1 + u(zeros);
        };
        const uint32_t profile = u(8);
        u(16);  // constraint flags, level
        ue();   // seq_parameter_set_id
        if (profile == 100 || profile == 110 || profile == 122 || profile == 244 || profile == 44 ||
            profile == 83 || profile == 86 || profile == 118 || profile == 128 || profile == 138 ||
            profile == 139 || profile == 134 || profile == 135) {
            if (ue() == 3)
                u(1);
            ue();
            ue();
            u(1);
            if (u(1))
                return -1;  // scaling matrices
        }
        ue();  // log2_max_frame_num_minus4
        const uint32_t poc = ue();
        if (poc == 0)
            ue();
        else if (poc == 1)
            return -1;
        return static_cast<int>(ue());
    }
    return -1;
}

void check_mode(EncoderConfig::Color mode, const std::vector<uint8_t>& stream)
{
    const char* name = mode == EncoderConfig::Color::Bt709Full ? "bt709-full" : "nvenc";
    const std::string file = std::string("nvenc_color_") + name + ".h264";
    FILE* f = std::fopen(file.c_str(), "wb");
    CHECK(f);
    if (!f)
        return;
    std::fwrite(stream.data(), 1, stream.size(), f);
    std::fclose(f);
    // the decoder's own output: no range or matrix conversion on the way
    const std::string yuv = run("ffmpeg -v error -f h264 -i " + file + " -f rawvideo -");
    const std::string tags = run("ffprobe -v error -show_entries stream=pix_fmt,color_range,color_space -of csv=p=0 " + file);
    std::printf("%s: %s", name, tags.c_str());
    // the picture buffer NVENC sizes from it (nvenc_gl.cpp): 2 references,
    // not the driver's default for the level (16 at 4K, +250 MiB a session)
    const int refs = sps_max_num_ref_frames(stream);
    std::printf("%s: max_num_ref_frames %d\n", name, refs);
    CHECK_EQ(refs, 2);
    CHECK_EQ(yuv.size(), static_cast<size_t>(kW * kH * 3 / 2));  // 8 bit 4:2:0, planar
    if (yuv.size() != static_cast<size_t>(kW * kH * 3 / 2))
        return;
    if (mode == EncoderConfig::Color::Bt709Full)
        CHECK(tags.find("pc") != std::string::npos && tags.find("bt709") != std::string::npos);
    else
        CHECK(tags.find("pc") == std::string::npos);
    const auto* d = reinterpret_cast<const uint8_t*>(yuv.data());
    for (int k = 0; k < 16; k++) {
        const int x = (k % 8) * (kW / 8) + kW / 16;
        const int row = k < 8 ? kH / 4 : kH * 3 / 4;
        const char* color = kColors[k < 8 ? k : 7 - k % 8];
        const Yuv got{d[row * kW + x], d[kW * kH + (row / 2) * (kW / 2) + x / 2],
                      d[kW * kH * 5 / 4 + (row / 2) * (kW / 2) + x / 2]};
        const Yuv want = expected(color, mode);
        const bool ok = std::abs(got.y - want.y) <= 2 && std::abs(got.u - want.u) <= 2 && std::abs(got.v - want.v) <= 2;
        std::printf("  %s: %3d,%3d,%3d want %3d,%3d,%3d%s\n", color, got.y, got.u, got.v, want.y, want.u,
                    want.v, ok ? "" : "  <-- off");
        CHECK(ok);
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
    for (const auto mode : {EncoderConfig::Color::Bt709Full, EncoderConfig::Color::NvencDefault}) {
        const auto stream = encode(mode);
        if (stream.empty() && g_failures == 0) {
            std::printf("skipped: no NVENC\n");
            return kSkip;
        }
        check_mode(mode, stream);
    }
    return test_result();
}
