// SPDX-License-Identifier: GPL-3.0-or-later
#include "encode/nvenc_gl.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <utility>

#define GL_GLEXT_PROTOTYPES 1
#include <GL/gl.h>
#include <GL/glext.h>

#define FFNV_LOG_FUNC(logctx, msg, ...) std::fprintf(stderr, msg, __VA_ARGS__)
#define FFNV_DEBUG_LOG_FUNC(logctx, msg, ...)
#include <ffnvcodec/dynlink_loader.h>

#include "encode/avc444_split_gl.h"
#include "encode/h264_ltr_fix.h"
#include "util/log.h"

namespace urdp {
namespace {

// The driver library is loaded once and kept for the process lifetime.
NvencFunctions* nvenc_library()
{
    static NvencFunctions* lib = [] {
        NvencFunctions* f = nullptr;
        if (nvenc_load_functions(&f, nullptr) < 0) {
            LOG_INFO("no NVENC here: cannot load libnvidia-encode.so.1");
            return static_cast<NvencFunctions*>(nullptr);
        }
        return f;
    }();
    return lib;
}

// The CUDA context of NVENC's sessions: one for the process, shared.
//
// An NV_ENC_DEVICE_TYPE_OPENGL session makes a CUDA context of its own inside
// the driver: 130 MiB of video memory a session (RTX 5060 Ti, driver 580),
// whatever the picture size, and none of it can be tuned from here. Sessions
// on one CUDA context of ours (NV_ENC_DEVICE_TYPE_CUDA, the views' textures
// through CUDA-OpenGL interop) share it, and its limits are set down: the
// stack each thread reserves (local memory, sized for every thread the GPU
// can run), the device malloc heap and the printf FIFO, none of which NVENC
// needs at that size (a kernel that needs more stack gets it at launch):
// 76 MiB for the process instead of 130 a session.
// URDP_AB_NVENC_DEVICE=gl: OpenGL device sessions (the driver's contexts), for A/B.
struct CudaShared
{
    CudaFunctions* cu = nullptr;
    CUcontext ctx = nullptr;
};

bool cuda_ok(CUresult r, const char* what)
{
    if (r != CUDA_SUCCESS)
        LOG_ERR("NVENC: %s failed %d", what, static_cast<int>(r));
    return r == CUDA_SUCCESS;
}

// NVENC takes frames only from a GL context on NVIDIA's device: on another
// GPU's (an integrated one given with --render-node) every session fails,
// so none is tried. Known once a context is current; the render node is the
// process's.
bool gl_on_nvidia()
{
    static std::atomic<int> known{-1};
    if (const int k = known.load(); k >= 0)
        return k;
    const char* vendor = reinterpret_cast<const char*>(glGetString(GL_VENDOR));
    if (!vendor)
        return true;  // no context current: NVENC tells
    const int k = std::strstr(vendor, "NVIDIA") != nullptr;
    if (known.exchange(k) == -1 && !k)
        LOG_INFO("NVENC: the GL context is on %s, not NVIDIA: no NVENC", vendor);
    return k;
}

// The GL context must be current: the CUDA device is the one it renders on.
// nullptr: no CUDA (no library, no device for the GL context) or A/B off; the
// sessions then use the OpenGL device type.
const CudaShared* cuda_shared()
{
    static std::mutex mx;
    static CudaShared shared;
    static bool tried = false;
    std::lock_guard lk(mx);
    if (tried)
        return shared.ctx ? &shared : nullptr;
    tried = true;
    if (const char* e = std::getenv("URDP_AB_NVENC_DEVICE"); e && std::strcmp(e, "gl") == 0) {
        LOG_INFO("NVENC: OpenGL device sessions (URDP_AB_NVENC_DEVICE=gl)");
        return nullptr;
    }
    CudaFunctions* cu = nullptr;
    if (cuda_load_functions(&cu, nullptr) < 0) {
        LOG_WARN("NVENC: no libcuda.so.1, OpenGL device sessions");
        return nullptr;
    }
    unsigned int n = 0;
    CUdevice dev = 0;
    if (!cuda_ok(cu->cuInit(0), "cuInit") ||
        !cuda_ok(cu->cuGLGetDevices(&n, &dev, 1, CU_GL_DEVICE_LIST_ALL), "cuGLGetDevices") || n == 0) {
        cuda_free_functions(&cu);
        return nullptr;
    }
    CUcontext ctx = nullptr;
    if (!cuda_ok(cu->cuCtxCreate(&ctx, CU_CTX_SCHED_BLOCKING_SYNC, dev), "cuCtxCreate")) {
        cuda_free_functions(&cu);
        return nullptr;
    }
    // the least each takes (a limit below it is rounded up)
    cu->cuCtxSetLimit(CU_LIMIT_STACK_SIZE, 0);
    cu->cuCtxSetLimit(CU_LIMIT_MALLOC_HEAP_SIZE, 0);
    cu->cuCtxSetLimit(CU_LIMIT_PRINTF_FIFO_SIZE, 0);
    CUcontext popped = nullptr;
    cu->cuCtxPopCurrent(&popped);
    char name[128] = "?";
    cu->cuDeviceGetName(name, sizeof name, dev);
    LOG_INFO("NVENC: CUDA device sessions on %s, one context for the process", name);
    shared.cu = cu;
    shared.ctx = ctx;
    return &shared;
}

// the shared context current on this thread for a scope
struct CudaScope
{
    const CudaShared* c;
    explicit CudaScope(const CudaShared* c) : c(c) { c->cu->cuCtxPushCurrent(c->ctx); }
    ~CudaScope()
    {
        CUcontext popped = nullptr;
        c->cu->cuCtxPopCurrent(&popped);
    }
};

const GUID& preset_guid(int preset)
{
    static const GUID* presets[] = {
        &NV_ENC_PRESET_P1_GUID, &NV_ENC_PRESET_P2_GUID, &NV_ENC_PRESET_P3_GUID,
        &NV_ENC_PRESET_P4_GUID, &NV_ENC_PRESET_P5_GUID, &NV_ENC_PRESET_P6_GUID,
        &NV_ENC_PRESET_P7_GUID,
    };
    if (preset < 1 || preset > 7)
        preset = 1;
    return *presets[preset - 1];
}

}  // namespace

struct NvencGlEncoder::Impl
{
    enum class SlotState { Free, Copied, Encoding };

    // one view's encoder input and output in a slot
    struct View
    {
        GLuint tex = 0;
        NV_ENC_REGISTERED_PTR reg = nullptr;
        NV_ENC_OUTPUT_PTR bitstream = nullptr;
        NV_ENC_INPUT_PTR mapped = nullptr;
        // CUDA device sessions: the texture through interop, mapped from
        // submit() until the slot is written again, and the CUDA array
        // NVENC has registered (re-registered if a map gives another)
        CUgraphicsResource cures = nullptr;
        CUarray array = nullptr;
        bool cu_mapped = false;
    };

    struct Slot
    {
        GLuint fbo = 0;
        View main;
        View aux;  // AVC444
        SlotState state = SlotState::Free;
        // filled by encode(), read by the collector
        uint32_t frame_id = 0;
        bool keyframe = false;
        bool with_aux = false;
        bool refine = false;  // the auxiliary view alone (refine())
        uint64_t capture_ns = 0;
        uint64_t copy_ns = 0;
    };

    EncoderConfig cfg;
    PictureSink sink;
    NV_ENCODE_API_FUNCTION_LIST fl{};
    // AVC444: both views go through this one session, the main view of a
    // frame and then its auxiliary one: MS-RDPEGFX has a single H.264 stream
    // for the two (standard clients feed both into one decoder). Each view
    // refers only to its own last picture, held as a long-term reference
    // (kLtrMain, kLtrAux): a view predicted from the other one would cost
    // nearly an intra picture every time. NVENC marks index 1 without the
    // MMCO 4 that allows it after an IDR; ltr_fix adds it (OpenH264 rejects
    // the stream without).
    void* enc = nullptr;
    const CudaShared* cuda = nullptr;  // CUDA device sessions; nullptr: OpenGL
    bool avc444 = false;
    int enc_w = 0, enc_h = 0;  // what is encoded: the band, aligned to 16 for AVC444
    Avc444SplitGl split;
    LtrIndexFix ltr_fix;  // the collector's
    std::vector<Slot> slots;
    int next_slot = 0;
    int copied_slot = -1;
    bool first = true;
    std::atomic<bool> aux_on{false};
    // the auxiliary view's next picture is an intra one: it has no picture
    // of its own to refer to (none yet, or an IDR came without it)
    std::atomic<bool> aux_first{true};
    int aux_slot = -1;  // encode() done, encode_aux() to come
    bool aux_key = false;
    // the last encode(), without its auxiliary view, which refine() can
    // encode: no copy_in() since (its views are still in the slot)
    int refine_slot = -1;

    static constexpr uint32_t kLtrMain = 0, kLtrAux = 1;
    // key: an IDR; intra: an intra picture that keeps the references (the
    // auxiliary view's first picture, and its first after an IDR without it)
    bool submit(View& v, bool key, bool intra, uint32_t ltr, uint32_t frame_id);
    void lost(Slot& s);

    std::mutex mx;
    std::condition_variable cv;
    std::deque<int> encoding;  // slot indices in submission order
    bool stop = false;
    std::thread collector;

    ~Impl();
    bool open();
    bool open_session(void** session);
    bool make_view(void* session, View& v);
    void free_view(void* session, View& v);
    void unmap_view(View& v);
    bool read_view(void* session, View& v, std::vector<uint8_t>* out);
    void collect_loop();
    const char* last_error(void* session = nullptr)
    {
        return fl.nvEncGetLastErrorString ? fl.nvEncGetLastErrorString(session ? session : enc) : "?";
    }
};

bool NvencGlEncoder::Impl::open_session(void** session)
{
    NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS op{};
    op.version = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
    op.deviceType = NV_ENC_DEVICE_TYPE_OPENGL;  // uses the current GL context
    if (cuda) {
        op.deviceType = NV_ENC_DEVICE_TYPE_CUDA;
        op.device = cuda->ctx;
    }
    op.apiVersion = NVENCAPI_VERSION;
    NVENCSTATUS st = fl.nvEncOpenEncodeSessionEx(&op, session);
    if (st != NV_ENC_SUCCESS) {
        LOG_ERR("nvEncOpenEncodeSessionEx(%s) failed %d", cuda ? "CUDA" : "OpenGL", static_cast<int>(st));
        *session = nullptr;
        return false;
    }

    const GUID preset = preset_guid(cfg.preset);
    NV_ENC_PRESET_CONFIG pc{};
    pc.version = NV_ENC_PRESET_CONFIG_VER;
    pc.presetCfg.version = NV_ENC_CONFIG_VER;
    st = fl.nvEncGetEncodePresetConfigEx(*session, NV_ENC_CODEC_H264_GUID, preset,
                                         NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY, &pc);
    if (st != NV_ENC_SUCCESS) {
        LOG_ERR("nvEncGetEncodePresetConfigEx failed %d: %s", static_cast<int>(st), last_error(*session));
        return false;
    }
    NV_ENC_CONFIG ec = pc.presetCfg;
    ec.gopLength = NVENC_INFINITE_GOPLENGTH;
    ec.frameIntervalP = 1;
    if (cfg.max_bitrate) {
        // capped (EncoderConfig::max_bitrate): at most max_bitrate, one picture's
        // worth of buffer, never finer than qp
        ec.rcParams.rateControlMode = NV_ENC_PARAMS_RC_VBR;
        ec.rcParams.averageBitRate = cfg.max_bitrate;
        ec.rcParams.maxBitRate = cfg.max_bitrate;
        ec.rcParams.vbvBufferSize = cfg.max_bitrate / static_cast<uint32_t>(std::max(cfg.fps, 1));
        ec.rcParams.vbvInitialDelay = ec.rcParams.vbvBufferSize;
        ec.rcParams.enableMinQP = 1;
        ec.rcParams.minQP = {static_cast<uint32_t>(cfg.qp), static_cast<uint32_t>(cfg.qp),
                             static_cast<uint32_t>(cfg.qp)};
    } else {
        ec.rcParams.rateControlMode = NV_ENC_PARAMS_RC_CONSTQP;
        ec.rcParams.constQP.qpInterP = static_cast<uint32_t>(cfg.qp);
        ec.rcParams.constQP.qpInterB = static_cast<uint32_t>(cfg.qp);
        ec.rcParams.constQP.qpIntra = static_cast<uint32_t>(cfg.qp);
    }
    ec.rcParams.zeroReorderDelay = 1;
    ec.encodeCodecConfig.h264Config.idrPeriod = NVENC_INFINITE_GOPLENGTH;
    ec.encodeCodecConfig.h264Config.repeatSPSPPS = 1;
    ec.encodeCodecConfig.h264Config.chromaFormatIDC = 1;
    if (avc444) {
        // per picture marked long-term references, one per view
        auto& h = ec.encodeCodecConfig.h264Config;
        h.enableLTR = 1;
        h.ltrTrustMode = 0;
        h.ltrNumFrames = 2;
        // the two long-term ones and the picture being encoded: with only 2
        // NVENC marks every picture as long-term 0, the auxiliary view
        // overwrites the main one's (tests/test_nvenc_avc444.cpp, still)
        h.maxNumRefFrames = 3;
    } else {
        // The picture buffer: left at 0, the driver sizes it for the level
        // (16 pictures at 4K: +315 MiB of video memory a session, against 63
        // with 2, measured on an RTX 5060 Ti); the guide's advice for less
        // memory is fewer references (NVENC programming guide, Recommended
        // NVENC Settings). Our pictures refer to the last one (P only, no
        // B, no LTR): 2 compress within 0.5% of the driver's default at
        // P1, P2, P5, P7 and better at P3, P4 (a scrolling 1080p sequence).
        // URDP_AB_NVENC_REFS=N: N (0: the driver's default), for A/B.
        static const uint32_t refs = [] {
            const char* e = std::getenv("URDP_AB_NVENC_REFS");
            return e ? static_cast<uint32_t>(std::max(std::atoi(e), 0)) : 2u;
        }();
        ec.encodeCodecConfig.h264Config.maxNumRefFrames = refs;
    }
    if (cfg.color == EncoderConfig::Color::Bt709Full || avc444) {
        // NVENC converts the RGB input with the matrix and range of these tags;
        // they also tell decoders that read them. The transfer is sRGB, what the
        // desktop's pixels are: a BT.709 transfer tag makes macOS show them lighter.
        // AVC444's views are converted by us, always so.
        auto& vui = ec.encodeCodecConfig.h264Config.h264VUIParameters;
        vui.videoSignalTypePresentFlag = 1;
        vui.videoFormat = NV_ENC_VUI_VIDEO_FORMAT_UNSPECIFIED;
        vui.videoFullRangeFlag = 1;
        vui.colourDescriptionPresentFlag = 1;
        vui.colourPrimaries = NV_ENC_VUI_COLOR_PRIMARIES_BT709;
        vui.transferCharacteristics = NV_ENC_VUI_TRANSFER_CHARACTERISTIC_SRGB;
        vui.colourMatrix = NV_ENC_VUI_MATRIX_COEFFS_BT709;
    }

    NV_ENC_INITIALIZE_PARAMS ip{};
    ip.version = NV_ENC_INITIALIZE_PARAMS_VER;
    ip.encodeGUID = NV_ENC_CODEC_H264_GUID;
    ip.presetGUID = preset;
    ip.tuningInfo = NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY;
    ip.encodeWidth = static_cast<uint32_t>(enc_w);
    ip.encodeHeight = static_cast<uint32_t>(enc_h);
    ip.darWidth = ip.encodeWidth;
    ip.darHeight = ip.encodeHeight;
    ip.maxEncodeWidth = ip.encodeWidth;
    ip.maxEncodeHeight = ip.encodeHeight;
    ip.frameRateNum = cfg.max_bitrate ? static_cast<uint32_t>(std::max(cfg.fps, 1)) : 144;
    ip.frameRateDen = 1;
    ip.enablePTD = 1;
    ip.encodeConfig = &ec;
    st = fl.nvEncInitializeEncoder(*session, &ip);
    if (st != NV_ENC_SUCCESS) {
        LOG_ERR("nvEncInitializeEncoder failed %d: %s", static_cast<int>(st), last_error(*session));
        return false;
    }
    return true;
}

// the input texture (AVC420: RGBA, NVENC converts; AVC444: an NV12 view
// drawn by the split) and the bitstream buffer of a view
bool NvencGlEncoder::Impl::make_view(void* session, View& v)
{
    NV_ENC_CREATE_BITSTREAM_BUFFER cbb{};
    cbb.version = NV_ENC_CREATE_BITSTREAM_BUFFER_VER;
    NVENCSTATUS st = fl.nvEncCreateBitstreamBuffer(session, &cbb);
    if (st != NV_ENC_SUCCESS) {
        LOG_ERR("nvEncCreateBitstreamBuffer failed %d", static_cast<int>(st));
        return false;
    }
    v.bitstream = cbb.bitstreamBuffer;
    const GLenum target = avc444 ? GL_TEXTURE_RECTANGLE : GL_TEXTURE_2D;
    glGenTextures(1, &v.tex);
    glBindTexture(target, v.tex);
    if (avc444)
        glTexStorage2D(target, 1, GL_R8, enc_w, enc_h * 3 / 2);
    else
        glTexStorage2D(target, 1, GL_RGBA8, enc_w, enc_h);
    glBindTexture(target, 0);

    if (cuda) {
        // registered with NVENC at the first submit(): a CUDA array of the
        // texture comes with its map
        CudaScope scope(cuda);
        return cuda_ok(cuda->cu->cuGraphicsGLRegisterImage(&v.cures, v.tex, target,
                                                           CU_GRAPHICS_REGISTER_FLAGS_READ_ONLY),
                       "cuGraphicsGLRegisterImage");
    }
    NV_ENC_INPUT_RESOURCE_OPENGL_TEX gltex{};
    gltex.texture = v.tex;
    gltex.target = target;
    NV_ENC_REGISTER_RESOURCE rr{};
    rr.version = NV_ENC_REGISTER_RESOURCE_VER;
    rr.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_OPENGL_TEX;
    rr.width = static_cast<uint32_t>(enc_w);
    rr.height = static_cast<uint32_t>(enc_h);
    rr.pitch = avc444 ? static_cast<uint32_t>(enc_w) : 0;
    rr.resourceToRegister = &gltex;
    rr.bufferFormat = avc444 ? NV_ENC_BUFFER_FORMAT_NV12 : NV_ENC_BUFFER_FORMAT_ABGR;
    rr.bufferUsage = NV_ENC_INPUT_IMAGE;
    st = fl.nvEncRegisterResource(session, &rr);
    if (st != NV_ENC_SUCCESS) {
        LOG_ERR("nvEncRegisterResource failed %d: %s", static_cast<int>(st), last_error(session));
        return false;
    }
    v.reg = rr.registeredResource;
    return true;
}

// the view's input given back by NVENC (and CUDA): before it is written
// again (copy_in) or freed; on the GL thread
void NvencGlEncoder::Impl::unmap_view(View& v)
{
    if (v.mapped && enc)
        fl.nvEncUnmapInputResource(enc, v.mapped);
    v.mapped = nullptr;
    if (v.cu_mapped) {
        CudaScope scope(cuda);
        cuda_ok(cuda->cu->cuGraphicsUnmapResources(1, &v.cures, nullptr), "cuGraphicsUnmapResources");
        v.cu_mapped = false;
    }
}

void NvencGlEncoder::Impl::free_view(void* session, View& v)
{
    if (session) {
        unmap_view(v);
        if (v.reg)
            fl.nvEncUnregisterResource(session, v.reg);
        if (v.bitstream)
            fl.nvEncDestroyBitstreamBuffer(session, v.bitstream);
    }
    if (v.cures) {
        CudaScope scope(cuda);
        cuda->cu->cuGraphicsUnregisterResource(v.cures);
    }
    if (v.tex)
        glDeleteTextures(1, &v.tex);
    v = View{};
}

bool NvencGlEncoder::Impl::open()
{
    if (!gl_on_nvidia())
        return false;
    NvencFunctions* lib = nvenc_library();
    if (!lib)
        return false;
    fl.version = NV_ENCODE_API_FUNCTION_LIST_VER;
    if (lib->NvEncodeAPICreateInstance(&fl) != NV_ENC_SUCCESS) {
        LOG_ERR("NvEncodeAPICreateInstance failed");
        return false;
    }
    avc444 = cfg.avc444 != EncoderConfig::Avc444::Off;
    enc_w = avc444 ? (cfg.width + 15) / 16 * 16 : cfg.width;
    enc_h = avc444 ? (cfg.height + 15) / 16 * 16 : cfg.height;
    cuda = cuda_shared();
    if (!open_session(&enc) || (avc444 && !split.init()))
        return false;
    if (avc444) {
        NV_ENC_CAPS_PARAM cp{};
        cp.version = NV_ENC_CAPS_PARAM_VER;
        cp.capsToQuery = NV_ENC_CAPS_NUM_MAX_LTR_FRAMES;
        int ltr = 0;
        if (fl.nvEncGetEncodeCaps(enc, NV_ENC_CODEC_H264_GUID, &cp, &ltr) != NV_ENC_SUCCESS || ltr < 2) {
            LOG_ERR("band %d: NVENC has %d long-term references, AVC444 needs 2", cfg.band, ltr);
            return false;
        }
    }

    slots.resize(static_cast<size_t>(cfg.depth));
    for (auto& s : slots) {
        if (!make_view(enc, s.main) || (avc444 && !make_view(enc, s.aux)))
            return false;
        if (!avc444) {
            glGenFramebuffers(1, &s.fbo);
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, s.fbo);
            glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s.main.tex, 0);
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
        }
    }
    collector = std::thread([this] { collect_loop(); });
    LOG_INFO("NVENC band %d: %dx%d, P%d, qp %d%s, cap %.1f Mbit/s (0: none), depth %d, %s%s%s", cfg.band, enc_w, enc_h,
             cfg.preset, cfg.qp, cfg.max_bitrate ? " at least" : "", cfg.max_bitrate / 1e6, cfg.depth,
             avc444 || cfg.color == EncoderConfig::Color::Bt709Full ? "BT.709 full range" : "driver default colors",
             !avc444 ? "" : cfg.avc444 == EncoderConfig::Avc444::V2 ? ", AVC444v2 views" : ", AVC444 views",
             cuda ? ", CUDA device" : ", OpenGL device");
    return true;
}

NvencGlEncoder::Impl::~Impl()
{
    {
        std::lock_guard lk(mx);
        stop = true;
    }
    cv.notify_all();
    if (collector.joinable())
        collector.join();
    for (auto& s : slots) {
        free_view(enc, s.main);
        free_view(enc, s.aux);
        if (s.fbo)
            glDeleteFramebuffers(1, &s.fbo);
    }
    if (enc)
        fl.nvEncDestroyEncoder(enc);
}

bool NvencGlEncoder::Impl::read_view(void* session, View& v, std::vector<uint8_t>* out)
{
    NV_ENC_LOCK_BITSTREAM lb{};
    lb.version = NV_ENC_LOCK_BITSTREAM_VER;
    lb.outputBitstream = v.bitstream;
    const NVENCSTATUS st = fl.nvEncLockBitstream(session, &lb);  // waits for the picture
    if (st != NV_ENC_SUCCESS) {
        LOG_ERR("band %d: nvEncLockBitstream failed %d", cfg.band, static_cast<int>(st));
        return false;
    }
    const auto* p = static_cast<const uint8_t*>(lb.bitstreamBufferPtr);
    out->assign(p, p + lb.bitstreamSizeInBytes);
    fl.nvEncUnlockBitstream(session, v.bitstream);
    return true;
}

void NvencGlEncoder::Impl::collect_loop()
{
    for (;;) {
        int idx;
        {
            std::unique_lock lk(mx);
            cv.wait(lk, [this] { return stop || !encoding.empty(); });
            if (encoding.empty())
                return;  // stop requested and nothing left to read
            idx = encoding.front();
        }
        Slot& s = slots[static_cast<size_t>(idx)];
        auto picture = [&](EncodedPicture::Part part) {
            EncodedPicture pic;
            pic.done_ns = now_ns();
            pic.frame_id = s.frame_id;
            pic.band = cfg.band;
            pic.keyframe = s.keyframe;
            pic.capture_ns = s.capture_ns;
            pic.copy_ns = s.copy_ns;
            pic.aux_v2 = cfg.avc444 == EncoderConfig::Avc444::V2;
            pic.part = part;
            return pic;
        };
        // the main view first (NVENC encodes in the order given): split, it
        // goes on before the auxiliary one is done
        const bool split = s.with_aux && cfg.avc444_split && !s.refine;
        EncodedPicture pic = picture(s.refine ? EncodedPicture::Part::Refine
                                     : split  ? EncodedPicture::Part::Main
                                              : EncodedPicture::Part::All);
        bool ok = s.refine || read_view(enc, s.main, &pic.data);
        if (ok && avc444 && !s.refine)
            ltr_fix.fix(&pic.data);
        if (ok && split) {
            pic.done_ns = now_ns();
            sink(std::move(pic));
            pic = picture(EncodedPicture::Part::Aux);
        }
        ok = ok && (!s.with_aux || read_view(enc, s.aux, &pic.aux));
        if (ok && s.with_aux)
            ltr_fix.fix(&pic.aux);
        pic.done_ns = now_ns();
        {
            std::lock_guard lk(mx);
            encoding.pop_front();
            s.state = SlotState::Free;  // still mapped; unmapped on the GL thread
        }
        cv.notify_all();
        pic.failed = !ok;
        sink(std::move(pic));
    }
}

std::unique_ptr<NvencGlEncoder> NvencGlEncoder::create(const EncoderConfig& cfg, PictureSink sink)
{
    auto impl = std::make_unique<Impl>();
    impl->cfg = cfg;
    impl->sink = std::move(sink);
    if (!impl->open())
        return nullptr;
    return std::unique_ptr<NvencGlEncoder>(new NvencGlEncoder(std::move(impl)));
}

NvencGlEncoder::NvencGlEncoder(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
NvencGlEncoder::~NvencGlEncoder() = default;

EncoderCaps NvencGlEncoder::caps()
{
    static std::mutex mx;
    static EncoderCaps known;
    std::lock_guard lk(mx);
    if (known.available)
        return known;
    if (!gl_on_nvidia())
        return {};
    NvencFunctions* lib = nvenc_library();
    if (!lib)
        return {};
    NV_ENCODE_API_FUNCTION_LIST fl{};
    fl.version = NV_ENCODE_API_FUNCTION_LIST_VER;
    if (lib->NvEncodeAPICreateInstance(&fl) != NV_ENC_SUCCESS)
        return {};
    NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS op{};
    op.version = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
    op.deviceType = NV_ENC_DEVICE_TYPE_OPENGL;
    if (const CudaShared* c = cuda_shared()) {
        // the sessions' device: no context of the driver's made and dropped
        op.deviceType = NV_ENC_DEVICE_TYPE_CUDA;
        op.device = c->ctx;
    }
    op.apiVersion = NVENCAPI_VERSION;
    void* session = nullptr;
    // NVENC refused the session now and then at a session's start (2026-12-05,
    // RTX 5060 Ti: 2, NV_ENC_ERR_UNSUPPORTED_DEVICE, the next start fine);
    // without its limits the engine count is unknown and a 4K desktop gets two
    // bands where the GPU has one engine. Asked again, 0.1-0.4 s apart; a
    // failure is not kept (the next desktop asks again).
    // URDP_TEST_NVENC_CAPS_FAIL=N: the first N sessions refused (tests).
    static int test_refusals = [] {
        const char* v = std::getenv("URDP_TEST_NVENC_CAPS_FAIL");
        return v ? std::atoi(v) : 0;
    }();
    NVENCSTATUS st = NV_ENC_ERR_GENERIC;
    for (int attempt = 0; attempt < 4; attempt++) {
        if (attempt > 0)
            std::this_thread::sleep_for(std::chrono::milliseconds(100 << (attempt - 1)));
        if (test_refusals > 0) {
            test_refusals--;
            st = NV_ENC_ERR_UNSUPPORTED_DEVICE;
        } else {
            st = fl.nvEncOpenEncodeSessionEx(&op, &session);
        }
        if (st == NV_ENC_SUCCESS)
            break;
        LOG_WARN("NVENC: no session to ask its limits (%d)%s", static_cast<int>(st),
                 attempt < 3 ? ", asked again" : "");
    }
    if (st != NV_ENC_SUCCESS)
        return {};
    auto ask = [&](NV_ENC_CAPS what) {
        NV_ENC_CAPS_PARAM cp{};
        cp.version = NV_ENC_CAPS_PARAM_VER;
        cp.capsToQuery = what;
        int v = 0;
        return fl.nvEncGetEncodeCaps(session, NV_ENC_CODEC_H264_GUID, &cp, &v) == NV_ENC_SUCCESS ? std::max(v, 0) : 0;
    };
    EncoderCaps c;
    c.available = true;
    c.max_width = ask(NV_ENC_CAPS_WIDTH_MAX);
    c.max_height = ask(NV_ENC_CAPS_HEIGHT_MAX);
    c.max_macroblocks = ask(NV_ENC_CAPS_MB_NUM_MAX);
    c.min_width = ask(NV_ENC_CAPS_WIDTH_MIN);
    c.min_height = ask(NV_ENC_CAPS_HEIGHT_MIN);
    c.engines = ask(NV_ENC_CAPS_NUM_ENCODER_ENGINES);
    const int mb_per_s = ask(NV_ENC_CAPS_MB_PER_SEC_MAX);
    const int ltr = ask(NV_ENC_CAPS_NUM_MAX_LTR_FRAMES);
    fl.nvEncDestroyEncoder(session);
    LOG_INFO("NVENC limits: %dx%d, %d macroblocks a picture, %d a second, %d long-term references, %dx%d at least, "
             "%d engine(s)",
             c.max_width, c.max_height, c.max_macroblocks, mb_per_s, ltr, c.min_width, c.min_height, c.engines);
    known = c;
    return c;
}

bool NvencGlEncoder::copy_in(int src_x, int src_y)
{
    Impl& m = *impl_;
    m.refine_slot = -1;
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
    for (auto* v : {&s.main, &s.aux})
        m.unmap_view(*v);
    if (m.avc444) {
        // straight from the framebuffer's texture into the two views
        GLint src = 0;
        glGetFramebufferAttachmentParameteriv(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                              GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME, &src);
        const Avc444Version v = m.cfg.avc444 == EncoderConfig::Avc444::V2 ? Avc444Version::V2 : Avc444Version::V1;
        if (!src || !m.split.split(v, static_cast<GLuint>(src), src_x, src_y, m.cfg.width, m.cfg.height,
                                   s.main.tex, s.aux.tex, m.enc_w, m.enc_h))
            return false;
    } else {
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, s.fbo);
        glBlitFramebuffer(src_x, src_y, src_x + m.cfg.width, src_y + m.cfg.height, 0, 0, m.cfg.width,
                          m.cfg.height, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        const GLenum ge = glGetError();
        if (ge != GL_NO_ERROR) {
            LOG_ERR("band %d: glBlitFramebuffer failed 0x%x", m.cfg.band, ge);
            return false;
        }
    }
    s.state = Impl::SlotState::Copied;
    m.copied_slot = idx;
    m.next_slot = (idx + 1) % static_cast<int>(m.slots.size());
    return true;
}

bool NvencGlEncoder::encode(uint32_t frame_id, uint64_t capture_ns, uint64_t copy_ns, bool keyframe)
{
    Impl& m = *impl_;
    if (m.copied_slot < 0)
        return false;
    Impl::Slot& s = m.slots[static_cast<size_t>(m.copied_slot)];
    m.copied_slot = -1;

    keyframe = keyframe || m.first;
    const bool with_aux = m.avc444 && m.aux_on.load();
    const bool aux_key = with_aux && (keyframe || m.aux_first);
    s.frame_id = frame_id;
    s.keyframe = keyframe;
    s.with_aux = with_aux;
    s.refine = false;
    s.capture_ns = capture_ns;
    s.copy_ns = copy_ns;
    {
        std::lock_guard lk(m.mx);
        s.state = Impl::SlotState::Encoding;
    }
    // the main view now; the auxiliary one with encode_aux(), after every
    // band's main view
    if (!m.submit(s.main, keyframe, false, Impl::kLtrMain, frame_id)) {
        m.lost(s);
        return false;
    }
    m.first = false;
    if (keyframe && !with_aux)
        m.aux_first = true;  // the IDR drops the auxiliary view's reference
    m.refine_slot = with_aux ? -1 : static_cast<int>(&s - m.slots.data());
    if (with_aux) {
        m.aux_slot = static_cast<int>(&s - m.slots.data());
        m.aux_key = aux_key;
        return true;
    }
    {
        std::lock_guard lk(m.mx);
        m.encoding.push_back(static_cast<int>(&s - m.slots.data()));
    }
    m.cv.notify_all();
    return true;
}

bool NvencGlEncoder::encode_aux()
{
    Impl& m = *impl_;
    if (m.aux_slot < 0)
        return true;
    Impl::Slot& s = m.slots[static_cast<size_t>(m.aux_slot)];
    m.aux_slot = -1;
    if (!m.submit(s.aux, false, m.aux_key, Impl::kLtrAux, s.frame_id)) {
        m.lost(s);
        return false;
    }
    m.aux_first = false;
    {
        std::lock_guard lk(m.mx);
        m.encoding.push_back(static_cast<int>(&s - m.slots.data()));
    }
    m.cv.notify_all();
    return true;
}

bool NvencGlEncoder::refine(uint32_t frame_id, uint64_t copy_ns)
{
    Impl& m = *impl_;
    if (!m.avc444 || m.refine_slot < 0)
        return false;
    Impl::Slot& s = m.slots[static_cast<size_t>(m.refine_slot)];
    m.refine_slot = -1;
    {
        // its main view read back (the views stay until the next copy_in())
        std::unique_lock lk(m.mx);
        m.cv.wait(lk, [&] { return s.state == Impl::SlotState::Free; });
        s.state = Impl::SlotState::Encoding;
    }
    s.frame_id = frame_id;
    s.keyframe = false;
    s.with_aux = true;
    s.refine = true;
    s.copy_ns = copy_ns;
    if (!m.submit(s.aux, false, m.aux_first, Impl::kLtrAux, frame_id)) {
        m.lost(s);
        return false;
    }
    m.aux_first = false;
    {
        std::lock_guard lk(m.mx);
        m.encoding.push_back(static_cast<int>(&s - m.slots.data()));
    }
    m.cv.notify_all();
    return true;
}

namespace {

// Tests (tests/integration/encoder_shortage.sh): URDP_TEST_NVENC_ENCODE_FAIL=
// FROM[:COUNT] fails NVENC's pictures from the FROM-th (counted from 1 over
// the process) on, COUNT of them (0 or none: all), as NVENC out of memory
// mid-stream.
bool test_encode_fails()
{
    static const std::pair<long, long> range = [] {
        const char* v = std::getenv("URDP_TEST_NVENC_ENCODE_FAIL");
        long from = 0, count = 0;
        if (v)
            std::sscanf(v, "%ld:%ld", &from, &count);
        return std::make_pair(from, count);
    }();
    static std::atomic<long> pictures{0};
    if (range.first <= 0)
        return false;
    const long n = ++pictures;
    return n >= range.first && (range.second <= 0 || n < range.first + range.second);
}

}  // namespace

bool NvencGlEncoder::Impl::submit(View& v, bool key, bool intra, uint32_t ltr, uint32_t frame_id)
{
    if (test_encode_fails()) {
        LOG_ERR("band %d: nvEncEncodePicture failed 10 (URDP_TEST_NVENC_ENCODE_FAIL)", cfg.band);
        return false;
    }
    void* session = enc;
    if (cuda && !v.cu_mapped) {
        // the texture's GL work done before CUDA's (and NVENC's) use of it
        CudaScope scope(cuda);
        CUarray array = nullptr;
        if (!cuda_ok(cuda->cu->cuGraphicsMapResources(1, &v.cures, nullptr), "cuGraphicsMapResources"))
            return false;
        v.cu_mapped = true;
        if (!cuda_ok(cuda->cu->cuGraphicsSubResourceGetMappedArray(&array, v.cures, 0, 0),
                     "cuGraphicsSubResourceGetMappedArray"))
            return false;
        if (array != v.array) {
            if (v.reg)
                fl.nvEncUnregisterResource(session, v.reg);
            v.reg = nullptr;
            NV_ENC_REGISTER_RESOURCE rr{};
            rr.version = NV_ENC_REGISTER_RESOURCE_VER;
            rr.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_CUDAARRAY;
            rr.width = static_cast<uint32_t>(enc_w);
            rr.height = static_cast<uint32_t>(enc_h);
            rr.pitch = avc444 ? static_cast<uint32_t>(enc_w) : static_cast<uint32_t>(enc_w) * 4;
            rr.resourceToRegister = array;
            rr.bufferFormat = avc444 ? NV_ENC_BUFFER_FORMAT_NV12 : NV_ENC_BUFFER_FORMAT_ABGR;
            rr.bufferUsage = NV_ENC_INPUT_IMAGE;
            const NVENCSTATUS rs = fl.nvEncRegisterResource(session, &rr);
            if (rs != NV_ENC_SUCCESS) {
                LOG_ERR("band %d: nvEncRegisterResource(CUDA array) failed %d: %s", cfg.band, static_cast<int>(rs),
                        last_error(session));
                return false;
            }
            v.reg = rr.registeredResource;
            v.array = array;
        }
    }
    NV_ENC_MAP_INPUT_RESOURCE map{};
    map.version = NV_ENC_MAP_INPUT_RESOURCE_VER;
    map.registeredResource = v.reg;
    NVENCSTATUS st = fl.nvEncMapInputResource(session, &map);
    if (st != NV_ENC_SUCCESS) {
        LOG_ERR("band %d: nvEncMapInputResource failed %d", cfg.band, static_cast<int>(st));
        return false;
    }
    v.mapped = map.mappedResource;
    NV_ENC_PIC_PARAMS pp{};
    pp.version = NV_ENC_PIC_PARAMS_VER;
    pp.inputWidth = static_cast<uint32_t>(enc_w);
    pp.inputHeight = static_cast<uint32_t>(enc_h);
    pp.inputPitch = avc444 ? static_cast<uint32_t>(enc_w) : 0;
    pp.inputBuffer = map.mappedResource;
    pp.bufferFmt = map.mappedBufferFmt;
    pp.outputBitstream = v.bitstream;
    pp.pictureStruct = NV_ENC_PIC_STRUCT_FRAME;
    pp.inputTimeStamp = frame_id;
    if (key)
        pp.encodePicFlags = NV_ENC_PIC_FLAG_FORCEIDR | NV_ENC_PIC_FLAG_OUTPUT_SPSPPS;
    else if (intra)
        pp.encodePicFlags = NV_ENC_PIC_FLAG_FORCEINTRA;
    if (avc444) {
        auto& h = pp.codecPicParams.h264PicParams;
        h.ltrMarkFrame = 1;
        h.ltrMarkFrameIdx = ltr;
        if (!key && !intra) {
            h.ltrUseFrames = 1;
            h.ltrUseFrameBitmap = 1u << ltr;
        }
    }
    st = fl.nvEncEncodePicture(session, &pp);
    if (st != NV_ENC_SUCCESS) {
        LOG_ERR("band %d: nvEncEncodePicture failed %d: %s", cfg.band, static_cast<int>(st), last_error(session));
        return false;
    }
    return true;
}

// a picture not encoded: its slot free again, and the streams start anew
// (the lost picture breaks their references)
void NvencGlEncoder::Impl::lost(Slot& s)
{
    std::lock_guard lk(mx);
    s.state = SlotState::Free;
    first = true;
    aux_first = true;
}

bool NvencGlEncoder::avc444() const { return impl_->avc444; }

void NvencGlEncoder::set_aux(bool on)
{
    impl_->aux_on = on;  // read on the GL thread with the next encode()
}

}  // namespace urdp
