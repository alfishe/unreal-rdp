// SPDX-License-Identifier: GPL-3.0-or-later
// OpenH264, loaded at run time (libopenh264.so.8 or .7: the distribution's
// package or Cisco's binary). BSD licensed; about half of x264's speed (its
// encoders share one thread pool, and its slices scale less).
#include <dlfcn.h>

#include <algorithm>
#include <cstddef>
#include <cstring>

#include <wels/codec_api.h>
#include <wels/codec_ver.h>

#include "encode/software_gl.h"
#include "util/log.h"

namespace urdp {
namespace {

struct OpenH264Library
{
    int (*create)(ISVCEncoder**) = nullptr;
    void (*destroy)(ISVCEncoder*) = nullptr;
    // 2.4 and 2.5: the structures without the PSNR fields 2.6 appended
    bool layout_24 = false;
};

// The frame's bitstream as 2.4 and 2.5 write it: SLayerBSInfo without
// rPsnr, so each layer, and what follows the array, sits earlier than in
// the 2.6 headers. The other structures only grew at their end: a 2.4
// library reads and writes the start of ours.
struct LayerBSInfo24
{
    unsigned char uiTemporalId;
    unsigned char uiSpatialId;
    unsigned char uiQualityId;
    EVideoFrameType eFrameType;
    unsigned char uiLayerType;
    int iSubSeqId;
    int iNalCount;
    int* pNalLengthInByte;
    unsigned char* pBsBuf;
};
static_assert(sizeof(LayerBSInfo24) == offsetof(SLayerBSInfo, rPsnr), "2.4's layer is 2.6's without rPsnr");
static_assert(offsetof(LayerBSInfo24, pBsBuf) == offsetof(SLayerBSInfo, pBsBuf));
static_assert(offsetof(LayerBSInfo24, iNalCount) == offsetof(SLayerBSInfo, iNalCount));

struct FrameBSInfo24
{
    int iLayerNum;
    LayerBSInfo24 sLayerInfo[MAX_LAYER_NUM_OF_FRAME];
    EVideoFrameType eFrameType;
    int iFrameSizeInBytes;
    long long uiTimeStamp;
};

// Loaded once and kept for the process lifetime. The C++ interface
// (ISVCEncoder's vtable) is the same from 2.4 to 2.6; the structures differ
// as above. Another major.minor is refused.
const OpenH264Library* openh264_library()
{
    static const OpenH264Library* lib = []() -> const OpenH264Library* {
        void* h = nullptr;
        for (const char* name : {"libopenh264.so.8", "libopenh264.so.7", "libopenh264.so"})
            if ((h = dlopen(name, RTLD_NOW | RTLD_LOCAL)))
                break;
        if (!h) {
            LOG_INFO("OpenH264: neither libopenh264.so.8 nor libopenh264.so.7 found");
            return nullptr;
        }
        using Version = OpenH264Version (*)();
        auto version = reinterpret_cast<Version>(dlsym(h, "WelsGetCodecVersion"));
        static OpenH264Library l;
        l.create = reinterpret_cast<int (*)(ISVCEncoder**)>(dlsym(h, "WelsCreateSVCEncoder"));
        l.destroy = reinterpret_cast<void (*)(ISVCEncoder*)>(dlsym(h, "WelsDestroySVCEncoder"));
        if (!version || !l.create || !l.destroy) {
            LOG_ERR("OpenH264: libopenh264 without its API");
            return nullptr;
        }
        static_assert(OPENH264_MAJOR == 2 && OPENH264_MINOR == 6, "new headers: check the layouts taken");
        const OpenH264Version v = version();
        if (v.uMajor != 2 || v.uMinor < 4 || v.uMinor > 6) {
            LOG_ERR("OpenH264: libopenh264 %u.%u.%u, takes 2.4 to 2.6", v.uMajor, v.uMinor, v.uRevision);
            return nullptr;
        }
        l.layout_24 = v.uMinor < 6;
        LOG_INFO("OpenH264: libopenh264 %u.%u.%u", v.uMajor, v.uMinor, v.uRevision);
        return &l;
    }();
    return lib;
}

class OpenH264Codec final : public SoftwareCodec
{
public:
    OpenH264Codec(const OpenH264Library* lib, ISVCEncoder* enc, int w, int h, int fps)
        : lib_(lib), enc_(enc), w_(w), h_(h), fps_(std::max(fps, 1)), u_(static_cast<size_t>(w) * h / 4),
          v_(u_.size())
    {
    }
    ~OpenH264Codec() override
    {
        enc_->Uninitialize();
        lib_->destroy(enc_);
    }
    const char* name() const override { return "OpenH264"; }

    bool encode(const uint8_t* y, const uint8_t* uv, bool idr, std::vector<uint8_t>* out) override
    {
        // NV12 to I420: OpenH264 takes no NV12
        for (size_t i = 0; i < u_.size(); i++) {
            u_[i] = uv[2 * i];
            v_[i] = uv[2 * i + 1];
        }
        SSourcePicture pic{};
        pic.iColorFormat = videoFormatI420;
        pic.iPicWidth = w_;
        pic.iPicHeight = h_;
        pic.iStride[0] = w_;
        pic.iStride[1] = pic.iStride[2] = w_ / 2;
        pic.pData[0] = const_cast<uint8_t*>(y);
        pic.pData[1] = u_.data();
        pic.pData[2] = v_.data();
        // ms, at the frame rate: its rate control takes the time between
        // pictures from these
        pic.uiTimeStamp = n_++ * 1000 / fps_;
        if (idr)
            enc_->ForceIntraFrame(true);
        if (lib_->layout_24) {
            FrameBSInfo24 info;
            std::memset(&info, 0, sizeof info);
            if (!encode_frame(&pic, &info))
                return false;
            return collect(info, out);
        }
        SFrameBSInfo info;
        std::memset(&info, 0, sizeof info);
        if (!encode_frame(&pic, &info))
            return false;
        return collect(info, out);
    }

private:
    bool encode_frame(SSourcePicture* pic, void* info)
    {
        if (enc_->EncodeFrame(pic, static_cast<SFrameBSInfo*>(info)) != cmResultSuccess) {
            LOG_ERR("OpenH264: EncodeFrame failed");
            return false;
        }
        return true;
    }

    template <class Frame>
    static bool collect(const Frame& info, std::vector<uint8_t>* out)
    {
        if (info.eFrameType == videoFrameTypeSkip || info.eFrameType == videoFrameTypeInvalid) {
            LOG_ERR("OpenH264: skipped a picture");
            return false;
        }
        out->clear();
        for (int i = 0; i < info.iLayerNum; i++) {
            const auto& li = info.sLayerInfo[i];
            size_t n = 0;
            for (int k = 0; k < li.iNalCount; k++)
                n += static_cast<size_t>(li.pNalLengthInByte[k]);
            out->insert(out->end(), li.pBsBuf, li.pBsBuf + n);  // Annex B already
        }
        return !out->empty();
    }

    const OpenH264Library* lib_;
    ISVCEncoder* enc_;
    int w_, h_, fps_;
    std::vector<uint8_t> u_, v_;
    long long n_ = 0;
};

}  // namespace

bool openh264_available() { return openh264_library() != nullptr; }

std::unique_ptr<SoftwareCodec> make_openh264(const EncoderConfig& cfg, int width, int height)
{
    const OpenH264Library* lib = openh264_library();
    if (!lib)
        return nullptr;
    ISVCEncoder* enc = nullptr;
    if (lib->create(&enc) != 0 || !enc) {
        LOG_ERR("band %d: WelsCreateSVCEncoder failed", cfg.band);
        return nullptr;
    }
    int quiet = WELS_LOG_QUIET;
    enc->SetOption(ENCODER_OPTION_TRACE_LEVEL, &quiet);
    SEncParamExt p{};  // a 2.4 library fills only the start
    enc->GetDefaultParams(&p);
    // capped: the camera's rate control; the screen content one raises the
    // QP by about 7 at most and stays far above the cap (16.7 Mbit/s for a
    // 4 Mbit/s cap, tests/test_bitrate_cap.cpp; 2026-11-28)
    p.iUsageType = cfg.max_bitrate ? CAMERA_VIDEO_REAL_TIME : SCREEN_CONTENT_REAL_TIME;
    p.iPicWidth = width;
    p.iPicHeight = height;
    // constant QP, as NVENC; capped (EncoderConfig::max_bitrate): at most
    // max_bitrate, never finer than qp
    p.iRCMode = cfg.max_bitrate ? RC_BITRATE_MODE : RC_OFF_MODE;
    p.fMaxFrameRate = cfg.max_bitrate ? static_cast<float>(std::max(cfg.fps, 1)) : 144;
    if (cfg.max_bitrate) {
        p.iTargetBitrate = static_cast<int>(cfg.max_bitrate);
        p.iMaxBitrate = static_cast<int>(cfg.max_bitrate);
    }
    p.iComplexityMode = LOW_COMPLEXITY;
    p.bEnableFrameSkip = false;
    p.uiIntraPeriod = 0;  // IDRs only when asked
    p.iEntropyCodingModeFlag = 0;
    // AVC444: the views alternate. OpenH264 predicts from the picture just
    // before only (the other view's), so its views come out mostly intra:
    // valid, about an intra picture each (x264 finds each view's own)
    p.iNumRefFrame = cfg.avc444 != EncoderConfig::Avc444::Off ? 2 : 1;
    p.bEnableSceneChangeDetect = false;
    p.iMinQp = cfg.qp;
    p.iMaxQp = cfg.max_bitrate ? 51 : cfg.qp;
    const int threads = std::min(software_threads(cfg), 16);
    p.iMultipleThreadIdc = threads;
    p.iSpatialLayerNum = 1;
    SSpatialLayerConfig& l = p.sSpatialLayers[0];
    l.iVideoWidth = width;
    l.iVideoHeight = height;
    l.fFrameRate = p.fMaxFrameRate;
    l.iDLayerQp = cfg.qp;
    if (cfg.max_bitrate) {
        l.iSpatialBitrate = static_cast<int>(cfg.max_bitrate);
        l.iMaxSpatialBitrate = static_cast<int>(cfg.max_bitrate);
    }
    l.sSliceArgument.uiSliceMode = threads > 1 ? SM_FIXEDSLCNUM_SLICE : SM_SINGLE_SLICE;
    l.sSliceArgument.uiSliceNum = static_cast<unsigned>(threads);
    // what RDP clients decode AVC with: BT.709, full range (the shader's)
    l.bVideoSignalTypePresent = true;
    l.uiVideoFormat = VF_UNDEF;
    l.bFullRange = true;
    l.bColorDescriptionPresent = true;
    l.uiColorPrimaries = CP_BT709;
    l.uiTransferCharacteristics = TRC_BT709;
    l.uiColorMatrix = CM_BT709;
    if (enc->InitializeExt(&p) != 0) {
        LOG_ERR("band %d: OpenH264 InitializeExt failed (%dx%d)", cfg.band, width, height);
        enc->Uninitialize();
        lib->destroy(enc);
        return nullptr;
    }
    int fmt = videoFormatI420;
    enc->SetOption(ENCODER_OPTION_DATAFORMAT, &fmt);
    return std::make_unique<OpenH264Codec>(lib, enc, width, height, cfg.fps);
}

}  // namespace urdp
