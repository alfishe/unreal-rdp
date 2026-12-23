// SPDX-License-Identifier: GPL-3.0-or-later
// H.264 on the Rockchip video encoder (RKVENC) through MPP.
//
// The encoder's input buffers are DMA-BUFs imported as GL textures: the
// split shader writes NV12 straight into what the encoder reads, the CPU
// touches no pixel.
//
// AVC444 as with NVENC: both views in one stream, each view refers only to
// its own last picture, held as long-term reference 0 (main) and 1
// (auxiliary). MPP writes the MMCO 4 that allows index 1 itself.
#include <dirent.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>

#define GL_GLEXT_PROTOTYPES 1
#define EGL_EGLEXT_PROTOTYPES 1
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GL/gl.h>
#include <GL/glext.h>
#include <drm_fourcc.h>

#include <rockchip/rk_mpi.h>
#include <rockchip/rk_venc_cfg.h>
#include <rockchip/rk_venc_ref.h>

#include "encode/software_gl.h"
#include "util/log.h"

namespace urdp {
namespace {

constexpr int kViews = 2;

class MppCodec final : public SoftwareCodec
{
public:
    ~MppCodec() override;
    bool open(const EncoderConfig& cfg, int width, int height);

    const char* name() const override { return "MPP"; }
    bool own_inputs() const override { return true; }
    uint32_t input(int slot, int view) override;
    bool encode_input(int slot, int view, bool idr, std::vector<uint8_t>* out) override;

private:
    struct Input
    {
        MppBuffer buffer = nullptr;
        EGLImageKHR image = EGL_NO_IMAGE_KHR;
        GLuint tex = 0;
    };

    bool configure(const EncoderConfig& cfg);
    bool set_references();

    MppCtx ctx_ = nullptr;
    MppApi* mpi_ = nullptr;
    MppBufferGroup group_ = nullptr;
    std::vector<Input> inputs_;  // [slot * kViews + view]
    int width_ = 0, height_ = 0;
    // of an input: the row length (the GPU wants 64), the rows of the luma plane
    int stride_ = 0, vstride_ = 0;
    int band_ = 0;
    bool avc444_ = false;
    bool need_idr_ = true;
    bool aux_has_ref_ = false;  // long-term 1 holds a picture
};

MppCodec::~MppCodec()
{
    auto destroy_image = reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(eglGetProcAddress("eglDestroyImageKHR"));
    if (ctx_)
        mpp_destroy(ctx_);
    for (Input& in : inputs_) {
        if (in.tex)
            glDeleteTextures(1, &in.tex);
        if (in.image != EGL_NO_IMAGE_KHR && destroy_image)
            destroy_image(eglGetCurrentDisplay(), in.image);
        if (in.buffer)
            mpp_buffer_put(in.buffer);
    }
    if (group_)
        mpp_buffer_group_put(group_);
}

bool MppCodec::open(const EncoderConfig& cfg, int width, int height)
{
    width_ = width;
    height_ = height;
    stride_ = (width + 63) / 64 * 64;
    vstride_ = height;
    band_ = cfg.band;
    avc444_ = cfg.avc444 != EncoderConfig::Avc444::Off;
    inputs_.resize(static_cast<size_t>(std::max(cfg.depth, 1)) * kViews);
    MppPollType wait_ms = static_cast<MppPollType>(1000);
    if (mpp_create(&ctx_, &mpi_) || mpi_->control(ctx_, MPP_SET_OUTPUT_TIMEOUT, &wait_ms) ||
        mpp_init(ctx_, MPP_CTX_ENC, MPP_VIDEO_CodingAVC)) {
        LOG_ERR("band %d: MPP: no H.264 encoder", band_);
        return false;
    }
    if (mpp_buffer_group_get_internal(&group_, MPP_BUFFER_TYPE_DRM)) {
        LOG_ERR("band %d: MPP: no buffer group", band_);
        return false;
    }
    return configure(cfg) && set_references();
}

bool MppCodec::configure(const EncoderConfig& cfg)
{
    MppEncCfg c = nullptr;
    if (mpp_enc_cfg_init(&c))
        return false;
    bool ok = !mpi_->control(ctx_, MPP_ENC_GET_CFG, c);
    auto set = [&](const char* key, int value) {
        if (ok && mpp_enc_cfg_set_s32(c, key, value)) {
            LOG_ERR("band %d: MPP refuses %s = %d", band_, key, value);
            ok = false;
        }
    };
    set("prep:width", width_);
    set("prep:height", height_);
    set("prep:hor_stride", stride_);
    set("prep:ver_stride", vstride_);
    set("prep:format", MPP_FMT_YUV420SP);
    // what the VUI says: the shader made the YUV
    set("prep:range", MPP_FRAME_RANGE_JPEG);
    set("prep:colorspace", MPP_FRAME_SPC_BT709);
    set("prep:colorprim", MPP_FRAME_PRI_BT709);
    set("prep:colortrc", MPP_FRAME_TRC_BT709);

    set("rc:fps_in_num", cfg.fps);
    set("rc:fps_in_denom", 1);
    set("rc:fps_out_num", cfg.fps);
    set("rc:fps_out_denom", 1);
    set("rc:gop", 0);  // IDRs only on request
    set("rc:qp_init", cfg.qp);
    set("rc:qp_min", cfg.qp);
    set("rc:qp_min_i", cfg.qp);
    set("rc:qp_ip", 0);
    if (cfg.max_bitrate) {
        // qp is the floor, harder pictures coarser, within the cap
        set("rc:mode", MPP_ENC_RC_MODE_VBR);
        set("rc:bps_target", static_cast<int>(cfg.max_bitrate));
        set("rc:bps_max", static_cast<int>(cfg.max_bitrate));
        set("rc:bps_min", static_cast<int>(cfg.max_bitrate / 16));
        set("rc:qp_max", 51);
        set("rc:qp_max_i", 51);
    } else {
        set("rc:mode", MPP_ENC_RC_MODE_FIXQP);
        set("rc:qp_max", cfg.qp);
        set("rc:qp_max_i", cfg.qp);
    }

    const int macroblocks = (width_ / 16) * (height_ / 16);
    set("h264:profile", 100);
    set("h264:level", macroblocks <= 8704 ? 42 : 52);
    set("h264:cabac_en", 1);
    set("h264:trans8x8", 1);
    ok = ok && !mpi_->control(ctx_, MPP_ENC_SET_CFG, c);
    mpp_enc_cfg_deinit(c);
    MppEncHeaderMode header = MPP_ENC_HEADER_MODE_EACH_IDR;
    ok = ok && !mpi_->control(ctx_, MPP_ENC_SET_HEADER_MODE, &header);
    if (!ok)
        LOG_ERR("band %d: MPP: cannot configure %dx%d", band_, width_, height_);
    return ok;
}

bool MppCodec::set_references()
{
    if (!avc444_)
        return true;  // the default: the last picture
    MppEncRefCfg ref = nullptr;
    if (mpp_enc_ref_cfg_init(&ref))
        return false;
    MppEncRefLtFrmCfg lt[kViews]{};
    for (int i = 0; i < kViews; i++) {
        lt[i].lt_idx = i;
        lt[i].ref_mode = REF_TO_PREV_LT_REF;
    }
    MppEncRefStFrmCfg st{};
    st.ref_mode = REF_TO_PREV_REF_FRM;
    const bool ok = !mpp_enc_ref_cfg_set_cfg_cnt(ref, kViews, 1) && !mpp_enc_ref_cfg_add_lt_cfg(ref, kViews, lt) &&
                    !mpp_enc_ref_cfg_add_st_cfg(ref, 1, &st) && !mpp_enc_ref_cfg_check(ref) &&
                    !mpi_->control(ctx_, MPP_ENC_SET_REF_CFG, ref);
    mpp_enc_ref_cfg_deinit(&ref);
    if (!ok)
        LOG_ERR("band %d: MPP: no two long-term references", band_);
    return ok;
}

uint32_t MppCodec::input(int slot, int view)
{
    Input& in = inputs_[static_cast<size_t>(slot * kViews + view)];
    if (in.tex)
        return in.tex;
    const size_t bytes = static_cast<size_t>(stride_) * vstride_ * 3 / 2;
    if (mpp_buffer_get(group_, &in.buffer, bytes)) {
        LOG_ERR("band %d: MPP: no input buffer of %zu bytes", band_, bytes);
        return 0;
    }
    auto create_image = reinterpret_cast<PFNEGLCREATEIMAGEKHRPROC>(eglGetProcAddress("eglCreateImageKHR"));
    auto image_target =
        reinterpret_cast<PFNGLEGLIMAGETARGETTEXTURE2DOESPROC>(eglGetProcAddress("glEGLImageTargetTexture2DOES"));
    if (!create_image || !image_target)
        return 0;
    // NV12 as one picture, the chroma rows under the luma rows, four bytes a
    // texel (the split shader writes four at a time)
    const EGLint attr[] = {EGL_WIDTH, stride_ / 4,
                           EGL_HEIGHT, vstride_ * 3 / 2,
                           EGL_LINUX_DRM_FOURCC_EXT, static_cast<EGLint>(DRM_FORMAT_ABGR8888),  // GL RGBA8, R first
                           EGL_DMA_BUF_PLANE0_FD_EXT, mpp_buffer_get_fd(in.buffer),
                           EGL_DMA_BUF_PLANE0_OFFSET_EXT, 0,
                           EGL_DMA_BUF_PLANE0_PITCH_EXT, stride_,
                           EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, 0,  // DRM_FORMAT_MOD_LINEAR
                           EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT, 0,
                           EGL_NONE};
    in.image = create_image(eglGetCurrentDisplay(), EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr, attr);
    if (in.image == EGL_NO_IMAGE_KHR) {
        LOG_ERR("band %d: MPP: the GPU cannot import the input buffer (0x%x)", band_, eglGetError());
        return 0;
    }
    glGenTextures(1, &in.tex);
    glBindTexture(GL_TEXTURE_2D, in.tex);
    image_target(GL_TEXTURE_2D, in.image);
    glBindTexture(GL_TEXTURE_2D, 0);
    const GLenum ge = glGetError();
    if (ge != GL_NO_ERROR) {
        LOG_ERR("band %d: MPP: no texture of the input buffer (0x%x)", band_, ge);
        return 0;
    }
    return in.tex;
}

bool MppCodec::encode_input(int slot, int view, bool idr, std::vector<uint8_t>* out)
{
    const Input& in = inputs_[static_cast<size_t>(slot * kViews + view)];
    idr = view == 0 && (idr || need_idr_);
    if (idr && mpi_->control(ctx_, MPP_ENC_SET_IDR_FRAME, nullptr))
        return false;

    MppFrame frame = nullptr;
    if (mpp_frame_init(&frame))
        return false;
    mpp_frame_set_width(frame, width_);
    mpp_frame_set_height(frame, height_);
    mpp_frame_set_hor_stride(frame, stride_);
    mpp_frame_set_ver_stride(frame, vstride_);
    mpp_frame_set_fmt(frame, MPP_FMT_YUV420SP);
    mpp_frame_set_buffer(frame, in.buffer);
    if (avc444_) {
        if (idr)
            aux_has_ref_ = false;  // an IDR drops every reference
        MppMeta meta = mpp_frame_get_meta(frame);
        mpp_meta_set_s32(meta, KEY_ENC_MARK_LTR, view);
        if (!idr)
            // without its own picture the auxiliary view starts from the main one
            mpp_meta_set_s32(meta, KEY_ENC_USE_LTR, view == 1 && aux_has_ref_ ? 1 : 0);
    }
    MppPacket packet = nullptr;
    bool ok = !mpi_->encode_put_frame(ctx_, frame) && !mpi_->encode_get_packet(ctx_, &packet) && packet;
    if (ok) {
        const auto* p = static_cast<const uint8_t*>(mpp_packet_get_pos(packet));
        const size_t n = mpp_packet_get_length(packet);
        out->assign(p, p + n);
        ok = n > 0;
    }
    if (packet)
        mpp_packet_deinit(&packet);
    mpp_frame_deinit(&frame);
    // after a lost picture the references are unknown
    need_idr_ = !ok;
    if (ok && view == 1)
        aux_has_ref_ = true;
    if (!ok)
        LOG_ERR("band %d: MPP: a picture failed", band_);
    return ok;
}

}  // namespace

bool mpp_available()
{
    return access("/dev/mpp_service", R_OK | W_OK) == 0;
}

int mpp_encoder_cores()
{
    int cores = 0;
    if (DIR* d = opendir("/proc/mpp_service")) {
        while (const dirent* e = readdir(d))
            cores += std::strncmp(e->d_name, "rkvenc-core", 11) == 0;
        closedir(d);
    }
    return std::max(cores, 1);
}

std::unique_ptr<SoftwareCodec> make_mpp(const EncoderConfig& cfg, int width, int height)
{
    if (!mpp_available())
        return nullptr;
    if (width < kMppMinWidth || height < kMppMinHeight) {
        LOG_WARN("band %d: MPP takes %dx%d at least, not %dx%d", cfg.band, kMppMinWidth, kMppMinHeight, width, height);
        return nullptr;
    }
    auto codec = std::make_unique<MppCodec>();
    if (!codec->open(cfg, width, height))
        return nullptr;
    return codec;
}

}  // namespace urdp
