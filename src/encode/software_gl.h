// SPDX-License-Identifier: GPL-3.0-or-later
// Software H.264 encoders with OpenGL input: the fallback when the GPU has
// no encoder the server can use.
//
// The GPU still does the colour work: the AVC444 split shader
// (encode/avc444_split_gl.h) draws the band's main view, NV12 in full range
// BT.709, exactly the picture AVC420 sends, and with AVC444 the auxiliary
// view, into textures; they are read back into a mapped pixel buffer, and
// an encoder thread hands them to a SoftwareCodec (x264 or OpenH264).
//
// AVC444 as with NVENC: both views in one H.264 stream (main N, aux N,
// main N+1, ...), what standard clients decode with one decoder. The codec
// keeps two reference pictures, so each view finds its own last picture
// among them (the encoder's motion search picks the better one per block:
// the stream is valid whichever it takes); after a run of frames without
// the auxiliary view, or an IDR, its picture is mostly intra blocks.
//
// The codec libraries are loaded at run time, as the NVIDIA driver's
// encoder is: nothing of them is needed to build, or to run on a GPU with
// an encoder.
//
// The Rockchip hardware encoder (encode/mpp_codec.cpp, built where MPP is
// installed) uses the same queue: it brings its own inputs, GPU memory the
// shader writes and the encoder reads, so nothing is read back.
#pragma once

#include <cstdint>
#include <memory>
#include <vector>

#include "encode/encoder.h"

namespace urdp {

// One band's H.264 stream from NV12 pictures; the encoder thread's.
class SoftwareCodec
{
public:
    virtual ~SoftwareCodec() = default;
    virtual const char* name() const = 0;
    // An Annex B picture of the NV12 picture (y: width x height, then uv:
    // width x height / 2 interleaved, both with stride width); an IDR if
    // idr, else a P picture (from the last one or two pictures with
    // AVC444). False on failure (logged).
    virtual bool encode(const uint8_t* y, const uint8_t* uv, bool idr, std::vector<uint8_t>* out)
    {
        return false;
    }
    // A hardware codec's own inputs instead of encode(): input() is an RGBA8
    // GL_TEXTURE_2D holding at least width x height * 3 / 2 bytes (NV12, four
    // bytes a texel) for a slot
    // (below cfg.depth) and view (0 main, 1 auxiliary), 0 on failure; GL
    // thread. encode_input() encodes what was drawn into it.
    virtual bool own_inputs() const { return false; }
    virtual uint32_t input(int slot, int view) { return 0; }
    virtual bool encode_input(int slot, int view, bool idr, std::vector<uint8_t>* out) { return false; }
};

// Mpp: hardware, only where built with it
enum class SoftwareKind { X264, OpenH264, Mpp };

// The codec for a band of width x height (aligned to 16), or nullptr if its
// library is missing or of another version, or it fails (logged). With
// cfg.avc444 it keeps two reference pictures.
std::unique_ptr<SoftwareCodec> make_x264(const EncoderConfig& cfg, int width, int height);
std::unique_ptr<SoftwareCodec> make_openh264(const EncoderConfig& cfg, int width, int height);
#ifdef URDP_MPP
std::unique_ptr<SoftwareCodec> make_mpp(const EncoderConfig& cfg, int width, int height);
bool mpp_available();
// MPP crashes (64x16) or writes a broken stream below this: measured on
// RK3588, MPP has no query for it
constexpr int kMppMinWidth = 64, kMppMinHeight = 48;
int mpp_encoder_cores();
#endif
// Whether the library can be loaded.
bool x264_available();
bool openh264_available();
// What the codec takes (measured with libx264 164 and OpenH264 2.4.1:
// x264 refuses a side over 16384, OpenH264 a picture over 36864
// macroblocks, H.264 level 5.2's largest frame, at any width); available:
// its library loads.
EncoderCaps software_caps(SoftwareKind kind);
// Threads for one band's codec: its share of the CPUs.
int software_threads(const EncoderConfig& cfg);

class SoftwareGlEncoder final : public Encoder
{
public:
    // The GL context must be current. nullptr if the codec cannot be made.
    static std::unique_ptr<SoftwareGlEncoder> create(SoftwareKind kind, const EncoderConfig& cfg, PictureSink sink);
    ~SoftwareGlEncoder() override;

    const char* name() const override;
    bool avc444() const override;
    bool copy_in(int src_x, int src_y) override;
    bool encode(uint32_t frame_id, uint64_t capture_ns, uint64_t copy_ns, bool keyframe) override;
    void set_aux(bool on) override;
    bool refine(uint32_t frame_id, uint64_t copy_ns) override;

private:
    struct Impl;
    explicit SoftwareGlEncoder(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

}  // namespace urdp
