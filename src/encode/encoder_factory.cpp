// SPDX-License-Identifier: GPL-3.0-or-later
#include "encode/encoder_factory.h"

#include "encode/nvenc_gl.h"
#include "encode/software_gl.h"
#include "util/log.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace urdp {

const char* backend_name(EncoderConfig::Backend b)
{
    switch (b) {
    case EncoderConfig::Backend::Auto:
        return "auto";
    case EncoderConfig::Backend::Nvenc:
        return "nvenc";
    case EncoderConfig::Backend::Mpp:
        return "mpp";
    case EncoderConfig::Backend::X264:
        return "x264";
    case EncoderConfig::Backend::OpenH264:
        return "openh264";
    }
    return "?";
}

namespace {

// Tests (tests/integration/encoder_shortage.sh): the first N calls fail, as
// when the GPU's encoder sessions or memory are used up by others.
// URDP_TEST_NVENC_FAIL: NVENC's; URDP_TEST_ENCODER_FAIL: every backend's.
bool test_fails(const char* env, std::atomic<int>& count)
{
    const char* v = std::getenv(env);
    if (!v)
        return false;
    return count.fetch_add(1) < std::atoi(v);
}

std::atomic<int> g_nvenc_calls{0};
std::atomic<int> g_encoder_calls{0};

}  // namespace

EncoderCaps encoder_caps(EncoderConfig::Backend backend)
{
    using B = EncoderConfig::Backend;
    // the backends create_encoder() may end at, each within its limits
    std::vector<EncoderCaps> each;
    if (backend == B::Auto || backend == B::Nvenc)
        each.push_back(NvencGlEncoder::caps());
    if (backend == B::Auto || backend == B::Mpp)
        each.push_back(software_caps(SoftwareKind::Mpp));
    if (backend == B::Auto || backend == B::X264)
        each.push_back(software_caps(SoftwareKind::X264));
    if (backend == B::Auto || backend == B::OpenH264)
        each.push_back(software_caps(SoftwareKind::OpenH264));
    EncoderCaps c;
    for (const EncoderCaps& e : each) {
        if (!e.available)
            continue;
        c = c.available ? caps_within(c, e) : e;
    }
    if (const char* v = std::getenv("URDP_TEST_ENCODER_CAPS")) {
        EncoderCaps t;
        t.available = true;
        if (std::sscanf(v, "%dx%d:%d", &t.max_width, &t.max_height, &t.max_macroblocks) >= 2) {
            c = caps_within(c.available ? c : t, t);
            LOG_WARN("encoder limits from URDP_TEST_ENCODER_CAPS: %s", v);
        }
    }
    return c;
}

std::unique_ptr<Encoder> create_encoder(const EncoderConfig& cfg, PictureSink sink)
{
    using B = EncoderConfig::Backend;
    if (test_fails("URDP_TEST_ENCODER_FAIL", g_encoder_calls)) {
        LOG_WARN("band %d: no encoder (URDP_TEST_ENCODER_FAIL)", cfg.band);
        return nullptr;
    }
    // each attempt gets a copy of the sink: the next one needs it
    if ((cfg.backend == B::Auto && !cfg.no_hardware) || cfg.backend == B::Nvenc) {
        if (test_fails("URDP_TEST_NVENC_FAIL", g_nvenc_calls))
            LOG_WARN("band %d: NVENC fails (URDP_TEST_NVENC_FAIL)", cfg.band);
        else if (auto e = NvencGlEncoder::create(cfg, sink))
            return e;
        if (cfg.backend == B::Nvenc)
            return nullptr;
        if (cfg.backend == B::Auto && software_caps(SoftwareKind::Mpp).available)
            LOG_INFO("band %d: no NVENC, using the Rockchip encoder", cfg.band);
        else
            LOG_WARN("band %d: no NVENC, falling back to software", cfg.band);
    }
    if ((cfg.backend == B::Auto && !cfg.no_hardware) || cfg.backend == B::Mpp) {
        if (software_caps(SoftwareKind::Mpp).available) {
            if (auto e = SoftwareGlEncoder::create(SoftwareKind::Mpp, cfg, sink))
                return e;
            LOG_WARN("band %d: no MPP encoder, falling back to software", cfg.band);
        }
        if (cfg.backend == B::Mpp)
            return nullptr;
    }
    // AVC420 only, whatever cfg.avc444 says
    if (cfg.backend == B::Auto || cfg.backend == B::X264) {
        if (auto e = SoftwareGlEncoder::create(SoftwareKind::X264, cfg, sink))
            return e;
        if (cfg.backend == B::X264)
            return nullptr;
    }
    return SoftwareGlEncoder::create(SoftwareKind::OpenH264, cfg, std::move(sink));
}

}  // namespace urdp
