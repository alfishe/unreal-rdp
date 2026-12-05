// SPDX-License-Identifier: GPL-3.0-or-later
// NVENC encoder with OpenGL input.
//
// The NVIDIA driver does not let NVENC (or CUDA) register memory imported
// from a foreign DMA-BUF, so each band is copied once inside VRAM into a
// texture the encoder owns. NVENC converts RGB to YUV itself. For AVC444
// a shader reads the framebuffer's texture and draws the two views (NV12)
// instead, and a second encoder session encodes the auxiliary one.
//
// Map/unmap of the input must happen on the thread that has the GL context
// current; reading the bitstream back works from another thread, which lets
// a collector thread return each picture as soon as it is done while the
// next ones are already encoding.
#pragma once

#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "encode/encoder.h"

namespace urdp {

class NvencGlEncoder final : public Encoder
{
public:
    // Creates the encoder session; the GL context must be current.
    static std::unique_ptr<NvencGlEncoder> create(const EncoderConfig& cfg, PictureSink sink);
    // What the GPU's NVENC takes (H.264): asked once of a session of its
    // own, kept for the process. Not available: no library, or no session
    // could be opened (asked again next time). The GL context must be current.
    static EncoderCaps caps();
    ~NvencGlEncoder() override;

    const char* name() const override { return "NVENC (OpenGL input)"; }
    bool avc444() const override;
    bool copy_in(int src_x, int src_y) override;
    bool encode(uint32_t frame_id, uint64_t capture_ns, uint64_t copy_ns, bool keyframe) override;
    void set_aux(bool on) override;
    bool encode_aux() override;
    bool refine(uint32_t frame_id, uint64_t copy_ns) override;

private:
    struct Impl;
    explicit NvencGlEncoder(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

}  // namespace urdp
