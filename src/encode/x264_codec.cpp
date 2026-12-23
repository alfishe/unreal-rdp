// SPDX-License-Identifier: GPL-3.0-or-later
// x264, loaded at run time (libx264.so.<build>): the software encoder of
// choice, about twice OpenH264's speed with sliced threads (each picture
// cut into slices encoded at once: no added latency, unlike x264's frame
// threads, which pipeline pictures).
#include <dlfcn.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>

#include <x264.h>

#include "encode/software_gl.h"
#include "util/log.h"

namespace urdp {
namespace {

struct X264Library
{
    int (*param_default_preset)(x264_param_t*, const char*, const char*) = nullptr;
    x264_t* (*open)(x264_param_t*) = nullptr;
    int (*encode)(x264_t*, x264_nal_t**, int*, x264_picture_t*, x264_picture_t*) = nullptr;
    void (*close)(x264_t*) = nullptr;
    void (*picture_init)(x264_picture_t*) = nullptr;
};

// x264's API holds within one build number (X264_BUILD, in the library's
// name and in its open function's). These builds have the API of the header
// in 3rdparty/x264 (164) to the byte: 165 only adds CPU flags for AArch64
// and LoongArch (Ubuntu 24.04 ships 164, 26.04 165). Another build is not
// loaded.
static_assert(X264_BUILD == 164, "a new x264.h: check which builds share its API");
constexpr int kX264Builds[] = {X264_BUILD, 165};

// Loaded once and kept for the process lifetime.
const X264Library* x264_library()
{
    static const X264Library* lib = []() -> const X264Library* {
        void* h = nullptr;
        int build = 0;
        for (int b : kX264Builds)
            if ((h = dlopen(("libx264.so." + std::to_string(b)).c_str(), RTLD_NOW | RTLD_LOCAL))) {
                build = b;
                break;
            }
        if (!h) {
            LOG_INFO("x264: neither libx264.so.%d nor libx264.so.%d found", kX264Builds[0], kX264Builds[1]);
            return nullptr;
        }
        const std::string open_name = "x264_encoder_open_" + std::to_string(build);
        static X264Library l;
        l.param_default_preset = reinterpret_cast<decltype(l.param_default_preset)>(dlsym(h, "x264_param_default_preset"));
        l.open = reinterpret_cast<decltype(l.open)>(dlsym(h, open_name.c_str()));
        l.encode = reinterpret_cast<decltype(l.encode)>(dlsym(h, "x264_encoder_encode"));
        l.close = reinterpret_cast<decltype(l.close)>(dlsym(h, "x264_encoder_close"));
        l.picture_init = reinterpret_cast<decltype(l.picture_init)>(dlsym(h, "x264_picture_init"));
        if (!l.param_default_preset || !l.open || !l.encode || !l.close || !l.picture_init) {
            LOG_ERR("x264: libx264.so.%d without the API of build %d", build, build);
            return nullptr;
        }
        LOG_INFO("x264: libx264.so.%d", build);
        return &l;
    }();
    return lib;
}

class X264Codec final : public SoftwareCodec
{
public:
    X264Codec(const X264Library* lib, x264_t* enc, int w, int h) : lib_(lib), enc_(enc), w_(w), h_(h) {}
    ~X264Codec() override { lib_->close(enc_); }
    const char* name() const override { return "x264"; }

    bool encode(const uint8_t* y, const uint8_t* uv, bool idr, std::vector<uint8_t>* out) override
    {
        x264_picture_t in, got;
        lib_->picture_init(&in);
        in.img.i_csp = X264_CSP_NV12;
        in.img.i_plane = 2;
        in.img.plane[0] = const_cast<uint8_t*>(y);
        in.img.plane[1] = const_cast<uint8_t*>(uv);
        in.img.i_stride[0] = in.img.i_stride[1] = w_;
        in.i_type = idr ? X264_TYPE_IDR : X264_TYPE_P;
        in.i_pts = pts_++;
        x264_nal_t* nal = nullptr;
        int n = 0;
        const int size = lib_->encode(enc_, &nal, &n, &in, &got);
        if (size <= 0 || n <= 0) {
            LOG_ERR("x264: encoding failed (%d)", size);
            return false;
        }
        // the NAL units' payloads follow each other in one buffer, Annex B
        out->assign(nal[0].p_payload, nal[0].p_payload + size);
        return true;
    }

private:
    const X264Library* lib_;
    x264_t* enc_;
    int w_, h_;
    int64_t pts_ = 0;
};

}  // namespace

bool x264_available() { return x264_library() != nullptr; }

std::unique_ptr<SoftwareCodec> make_x264(const EncoderConfig& cfg, int width, int height)
{
    const X264Library* lib = x264_library();
    if (!lib)
        return nullptr;
    x264_param_t p;
    // ultrafast: the speed for 4K at 60 fps and more; zerolatency: no
    // lookahead, no B pictures, sliced threads (every picture out at once)
    if (lib->param_default_preset(&p, "ultrafast", "zerolatency") < 0)
        return nullptr;
    p.i_log_level = X264_LOG_ERROR;
    p.i_width = width;
    p.i_height = height;
    p.i_csp = X264_CSP_NV12;
    p.i_threads = software_threads(cfg);
    p.b_sliced_threads = 1;
    // AVC444: the views alternate, each predicts from its own last picture,
    // one picture back
    p.i_frame_reference = cfg.avc444 != EncoderConfig::Avc444::Off ? 2 : 1;
    p.i_fps_num = static_cast<uint32_t>(std::max(cfg.fps, 1));
    p.i_fps_den = 1;
    p.i_keyint_max = X264_KEYINT_MAX_INFINITE;  // IDRs only when asked
    p.i_scenecut_threshold = 0;
    if (cfg.max_bitrate) {
        // capped (EncoderConfig::max_bitrate): at most max_bitrate, never finer than
        // qp; four pictures' worth of buffer: with one x264 stays at about
        // half the cap (15.6 Mbit/s of 30 on grain, 2026-11-28), with four
        // at 90 % (tests/test_bitrate_cap.cpp)
        const int kbit = static_cast<int>(cfg.max_bitrate / 1000);
        p.rc.i_rc_method = X264_RC_ABR;
        p.rc.i_bitrate = kbit;
        p.rc.i_vbv_max_bitrate = kbit;
        p.rc.i_vbv_buffer_size = std::max(kbit * 4 / std::max(cfg.fps, 1), 1);
        p.rc.i_qp_min = cfg.qp;
    } else {
        p.rc.i_rc_method = X264_RC_CQP;  // constant QP, as NVENC
        p.rc.i_qp_constant = cfg.qp;
    }
    p.b_repeat_headers = 1;  // SPS and PPS with every IDR
    p.b_annexb = 1;
    // what RDP clients decode AVC with: BT.709, full range (the shader's)
    p.vui.b_fullrange = 1;
    p.vui.i_colorprim = 1;
    p.vui.i_transfer = 1;
    p.vui.i_colmatrix = 1;
    x264_t* enc = lib->open(&p);
    if (!enc) {
        LOG_ERR("band %d: x264_encoder_open failed (%dx%d)", cfg.band, width, height);
        return nullptr;
    }
    return std::make_unique<X264Codec>(lib, enc, width, height);
}

}  // namespace urdp
