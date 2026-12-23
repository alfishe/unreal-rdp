// SPDX-License-Identifier: GPL-3.0-or-later
// AVC444's two views ([MS-RDPEGFX] 3.3.8.3.2/3.3.8.3.3, encode/avc444_layout.h)
// made from an RGB band on the GPU, in one compute pass: each 2x2 block of
// the band is converted once to full range BT.709 Y'CbCr (rounded to 8
// bits, as the layout reference does) and written to both views, NV12 (Y
// rows, then U and V interleaved) in GL_R8 rectangle textures of width x
// height * 3 / 2: what NVENC takes as NV12 input. width and height are the band's, aligned to 16; pixels past
// the band's own size repeat its last column and row.
//
// The source is read through a sampler object (nearest, no mipmaps), so the
// compositor's imported textures, which are incomplete for sampling with
// their own state, are read as they are: no copy before.
//
// GL thread only, with the context current.
#pragma once

#include <GL/gl.h>

#include "encode/avc444_layout.h"

namespace urdp {

class Avc444SplitGl
{
public:
    Avc444SplitGl() = default;
    ~Avc444SplitGl();
    Avc444SplitGl(const Avc444SplitGl&) = delete;
    Avc444SplitGl& operator=(const Avc444SplitGl&) = delete;

    // packed: the views are GL_TEXTURE_2D, GL_RGBA8, width / 4 x height * 3 / 2
    // (the same bytes; imported buffers), written four bytes at a time
    bool init(bool packed = false);
    // Writes the views of rows [src_y, src_y + band_h) and columns
    // [src_x, src_x + band_w) of `src` into main_tex and aux_tex (made by the caller:
    // GL_TEXTURE_RECTANGLE, GL_R8 immutable storage, width x height * 3 / 2),
    // at the aligned size.
    bool split(Avc444Version v, GLuint src, int src_x, int src_y, int band_w, int band_h, GLuint main_tex, GLuint aux_tex,
               int width, int height);

private:
    bool packed_ = false;
    GLuint program_ = 0;
    GLuint sampler_ = 0;
    GLint u_origin_ = -1, u_size_ = -1, u_aligned_ = -1, u_v2_ = -1;
};

}  // namespace urdp
