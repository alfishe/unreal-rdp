// SPDX-License-Identifier: GPL-3.0-or-later
// Encoder interface. An encoder owns one tile of the desktop (a band, or a
// part of one where the band is wider than the encoder takes) and produces
// one H.264 stream for it. Encoders are deliberately simple (constant QP,
// no rate control of their own): the capture side decides when a frame is
// encoded, and every encoded picture reports its timings so that decision
// can be based on what the encoder really does.
#pragma once

#include <cstdint>
#include <functional>
#include <vector>

namespace urdp {

struct EncodedPicture
{
    uint32_t frame_id = 0;
    int band = 0;
    bool keyframe = false;
    std::vector<uint8_t> data;  // Annex B H.264 (AVC444: the main view)
    std::vector<uint8_t> aux;   // AVC444: the auxiliary view; empty: AVC420
    bool aux_v2 = false;        // its layout: AVC444v2, else AVC444
    // AVC444 with the views apart (EncoderConfig::avc444_split): Main has
    // the main view (data) and the auxiliary one follows as Aux (in aux,
    // data empty); All: what there is, in one. Refine: the auxiliary view
    // alone (in aux) of the last picture, which went without it
    // (Encoder::refine()), a frame of its own
    enum class Part { All, Main, Aux, Refine };
    Part part = Part::All;
    // the encoder took the picture but made nothing of it (data is not
    // valid): told, as the frame would be waited for forever
    bool failed = false;
    uint64_t capture_ns = 0;    // compositor timestamp, CLOCK_MONOTONIC, 0 if unknown
    uint64_t copy_ns = 0;       // when the copy into the encoder input started
    uint64_t done_ns = 0;       // when the bitstream was read back
};

using PictureSink = std::function<void(EncodedPicture&&)>;

// The largest and smallest picture one encoder of a backend takes
// (encoder_caps(), encode/encoder_factory.h). The desktop is split into
// tiles within these before any encoder is made, so a size no encoder takes
// never comes to a failed creation and a fallback. 0: no limit.
struct EncoderCaps
{
    bool available = false;  // the backend's library loads (NVENC: a session opens)
    int max_width = 0;
    int max_height = 0;
    int max_macroblocks = 0;  // 16x16 blocks in one picture
    // NVENC since Turing: 145x49 for H.264 (Maxwell took 33x17)
    int min_width = 0;
    int min_height = 0;
    // encoder engines that work in parallel (NVENC: 1 on an RTX 5060 Ti, 2
    // on a GTX 980 Ti); 0: not known (software)
    int engines = 0;
};

// Within both: the smaller of each largest, the larger of each smallest, the
// fewer engines (0 counts as none).
inline EncoderCaps caps_within(const EncoderCaps& a, const EncoderCaps& b)
{
    auto least = [](int x, int y) { return !x ? y : !y ? x : x < y ? x : y; };
    EncoderCaps c;
    c.available = a.available && b.available;
    c.max_width = least(a.max_width, b.max_width);
    c.max_height = least(a.max_height, b.max_height);
    c.max_macroblocks = least(a.max_macroblocks, b.max_macroblocks);
    c.min_width = a.min_width > b.min_width ? a.min_width : b.min_width;
    c.min_height = a.min_height > b.min_height ? a.min_height : b.min_height;
    c.engines = least(a.engines, b.engines);
    return c;
}

struct EncoderConfig
{
    int width = 0;
    int height = 0;
    int band = 0;
    int qp = 23;
    // bit/s this band's stream may take at most (its share of a cap for the
    // whole picture, band_bitrate()); 0: constant QP, no cap. The server's
    // own balancing sets it, no client or profile does. With
    // a cap qp is the floor: no picture is coded finer than at qp, harder
    // ones coarser, to stay within the cap (a picture's worth of buffer,
    // x264 four: nothing waits for the rate control).
    uint32_t max_bitrate = 0;
    int fps = 60;    // pictures a second: the cap's time base
    int preset = 1;  // NVENC P1 (fastest) .. P7
    int depth = 2;   // pictures that may be in the encoder at once
    // Which encoder: Auto takes NVENC if the GPU has it, else the Rockchip
    // encoder (MPP), else x264, else OpenH264 on the CPU
    // (encode/encoder_factory.h)
    enum class Backend { Auto, Nvenc, Mpp, X264, OpenH264 };
    Backend backend = Backend::Auto;
    // Auto without the hardware encoders (NVENC, MPP): the pipeline's failed
    // pictures in a row (out of memory mid-stream, the GPU shared with others)
    bool no_hardware = false;
    int bands = 1;       // bands of the frame (software: each band's share of the CPUs)
    int sw_threads = 0;  // software encoder threads per band; 0: the band's share
    // The YUV the stream carries. Bt709Full is what RDP clients decode AVC with
    // (BT.709, full range, as FreeRDP and Windows clients do); NvencDefault is the
    // driver's own untagged BT.709 limited range, kept for A/B tests: clients
    // show it washed out (black as 16, white as 235).
    enum class Color { Bt709Full, NvencDefault };
    Color color = Color::Bt709Full;
    // AVC444 ([MS-RDPEGFX] 3.3.8.3.2/3.3.8.3.3): the band split into a main
    // and an auxiliary view on the GPU (encode/avc444_split_gl.h), each
    // encoded as its own stream at the band's size aligned to 16. Off: NVENC
    // converts the RGB itself, AVC420 only.
    enum class Avc444 { Off, V1, V2 };
    Avc444 avc444 = Avc444::Off;
    // AVC444: each view handed on as soon as it is encoded (the main one as
    // fast as AVC420, the colour detail a few ms later), else both together
    // (the default: what the specification's clients show without flicker)
    bool avc444_split = false;
    // AVC444 while the picture moves: frames that come right after each
    // other without the colour detail (AVC420 frames of the same stream),
    // the detail of the last one once the picture stands (Avc444Motion).
    // Read by the pipeline; false: every frame in full colour
    bool avc444_adaptive = true;
};

// Runs on the capture (GL) thread except where noted.
class Encoder
{
public:
    virtual ~Encoder() = default;
    virtual const char* name() const = 0;
    // Whether it encodes AVC444's auxiliary view (set_aux(), encode_aux(),
    // refine()); false: AVC420 pictures only, whatever the client takes.
    virtual bool avc444() const { return false; }

    // Copies the tile at (src_x, src_y), width x height, from the
    // framebuffer bound to GL_READ_FRAMEBUFFER into a free encoder input.
    // Blocks while every input is still being encoded. The caller flushes GL
    // afterwards. Without an encode() the next copy_in() replaces the copy.
    virtual bool copy_in(int src_x, int src_y) = 0;
    // Starts encoding the input filled by the last copy_in(). The picture
    // is delivered to the sink from an encoder thread.
    virtual bool encode(uint32_t frame_id, uint64_t capture_ns, uint64_t copy_ns,
                        bool keyframe) = 0;
    // AVC444 encoders: whether the auxiliary view is encoded too, from the
    // next encode() on (the client takes AVC444, or the picture stands).
    // The view refers to its own last picture, however long ago that was;
    // after an IDR without it, it starts with an intra picture. Any thread.
    virtual void set_aux(bool on) { (void)on; }
    // AVC444: starts encoding the auxiliary view of the last encode(). The
    // caller starts every band's main view first, so that none waits behind
    // another's auxiliary one in the encoder hardware.
    virtual bool encode_aux() { return true; }
    // AVC444: encodes the auxiliary view of the last encode(), which went
    // without it, as a picture of its own (Part::Refine, frame_id). False
    // if there is none, or another copy_in() came since. GL thread.
    virtual bool refine(uint32_t frame_id, uint64_t copy_ns)
    {
        (void)frame_id;
        (void)copy_ns;
        return false;
    }
};

}  // namespace urdp
