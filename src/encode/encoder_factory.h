// SPDX-License-Identifier: GPL-3.0-or-later
// Picks the encoder of a band (EncoderConfig::backend).
//
// Every encoder takes the band from the framebuffer bound for reading on
// the GL thread (Encoder::copy_in()). The ones there are:
// - NVENC (encode/nvenc_gl.h): NVIDIA GPUs; AVC420 and AVC444.
// - x264, OpenH264 (encode/software_gl.h): any CPU, the fallback; AVC420.
//   x264 (GPL) is about twice as fast; OpenH264 (BSD) where it is missing.
// All libraries are loaded at run time: the server runs wherever one of
// them is there. Another hardware encoder (VA-API for Intel and AMD) is one
// more Encoder: the split shader draws the views into textures the
// encoder's surfaces back (as NVENC's registered textures).
#pragma once

#include <memory>

#include "encode/encoder.h"

namespace urdp {

// The encoder for cfg.backend; Auto: NVENC, else x264, else OpenH264. The GL context
// must be current. nullptr if none can be made (logged).
std::unique_ptr<Encoder> create_encoder(const EncoderConfig& cfg, PictureSink sink);

const char* backend_name(EncoderConfig::Backend b);

// What every encoder create_encoder() may make for `backend` takes. Auto:
// within NVENC's limits (where it is there) and the software codecs' it
// may fall back to, so that the tiles fit whichever encoder a tile gets.
// The GL context must be current.
// URDP_TEST_ENCODER_CAPS=WxH[:MACROBLOCKS] (tests): smaller limits on top.
EncoderCaps encoder_caps(EncoderConfig::Backend backend);

}  // namespace urdp
