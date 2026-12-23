// SPDX-License-Identifier: GPL-3.0-or-later
#define GL_GLEXT_PROTOTYPES 1
#include <GL/gl.h>
#include <GL/glext.h>

#include "encode/avc444_split_gl.h"

#include <initializer_list>

#include "util/log.h"

namespace urdp {
namespace {

// One invocation per 2x2 block of the band: its four pixels converted once
// (full range BT.709 in 16 bit fixed point: integers, the same on every GPU
// and in the tests' reference), every byte of both views that comes from
// them written. Row 0 of the views is the first row of the textures'
// memory, what NVENC reads as the top; texelFetch row 0 of the source is
// its first row too.
const char* const kCommon = R"(
uniform sampler2D src;
uniform ivec2 origin;
uniform ivec2 size;
uniform ivec2 aligned;
uniform int v2;

ivec3 yuv(ivec2 p)
{
    p = clamp(p, ivec2(0), size - 1);
    const ivec3 c = ivec3(round(texelFetch(src, origin + p, 0).rgb * 255.0));
    const int y = (13933 * c.r + 46871 * c.g + 4732 * c.b + 32768) >> 16;
    const int u = (-7509 * c.r - 25259 * c.g + 32768 * c.b + (128 << 16) + 32768) >> 16;
    const int v = (32768 * c.r - 29763 * c.g - 3005 * c.b + (128 << 16) + 32768) >> 16;
    return clamp(ivec3(y, u, v), 0, 255);
}
)";

// A byte an image store: GL_R8 views, what NVENC takes and the software
// encoders' read-back wants.
const char* const kBytes = R"(
layout(local_size_x = 16, local_size_y = 8) in;
layout(r8) uniform writeonly image2DRect main_img;
layout(r8) uniform writeonly image2DRect aux_img;
void put_main(int x, int y, int v) { imageStore(main_img, ivec2(x, y), vec4(float(v) / 255.0)); }
void put_aux(int x, int y, int v) { imageStore(aux_img, ivec2(x, y), vec4(float(v) / 255.0)); }

void main()
{
    const int W = aligned.x, H = aligned.y;
    const int bx = int(gl_GlobalInvocationID.x), by = int(gl_GlobalInvocationID.y);
    if (bx >= W / 2 || by >= H / 2)
        return;
    const int x = 2 * bx, y = 2 * by;
    // a b
    // c d
    const ivec3 a = yuv(ivec2(x, y)), b = yuv(ivec2(x + 1, y)), c = yuv(ivec2(x, y + 1)), d = yuv(ivec2(x + 1, y + 1));
    put_main(x, y, a.x);
    put_main(x + 1, y, b.x);
    put_main(x, y + 1, c.x);
    put_main(x + 1, y + 1, d.x);
    put_main(x, H + by, (a.y + b.y + c.y + d.y) >> 2);
    put_main(x + 1, H + by, (a.z + b.z + c.z + d.z) >> 2);
    if (v2 == 0) {
        // the odd row's chroma into the luma: U in rows 0..7 of each 16, V in 8..15
        const int r = 16 * (by / 8) + by % 8;
        put_aux(x, r, c.y);
        put_aux(x + 1, r, d.y);
        put_aux(x, r + 8, c.z);
        put_aux(x + 1, r + 8, d.z);
        // the even row's odd column into the chroma
        put_aux(x, H + by, b.y);
        put_aux(x + 1, H + by, b.z);
    } else {
        // the odd columns into the luma: U left, V right
        put_aux(bx, y, b.y);
        put_aux(bx, y + 1, d.y);
        put_aux(W / 2 + bx, y, b.z);
        put_aux(W / 2 + bx, y + 1, d.z);
        // the odd row's even columns: x % 4 == 0 to the U plane, 2 to the V
        // plane (NV12: even, odd bytes); U in its left quarter, V in the right
        const int cx = bx / 2, k = bx % 2;
        put_aux(2 * cx + k, H + by, c.y);
        put_aux(2 * (cx + W / 4) + k, H + by, c.z);
    }
}
)";

// The same views, four bytes an image store: GL_RGBA8 views a quarter as
// wide, for imported buffers (MPP), where a store is a write to memory. One
// invocation per 8x2 block; positions below are in texels of 4 bytes.
const char* const kPacked = R"(
layout(local_size_x = 8, local_size_y = 8) in;
layout(rgba8) uniform writeonly image2D main_img;
layout(rgba8) uniform writeonly image2D aux_img;
void put_main(int x, int y, ivec4 v) { imageStore(main_img, ivec2(x, y), vec4(v) / 255.0); }
void put_aux(int x, int y, ivec4 v) { imageStore(aux_img, ivec2(x, y), vec4(v) / 255.0); }

void main()
{
    const int W = aligned.x, H = aligned.y;
    const int gx = int(gl_GlobalInvocationID.x), by = int(gl_GlobalInvocationID.y);
    if (gx >= W / 8 || by >= H / 2)
        return;
    const int y = 2 * by;
    // four 2x2 blocks:  a b
    //                   c d
    ivec3 a[4], b[4], c[4], d[4];
    ivec2 uv[4];  // their chroma
    for (int i = 0; i < 4; i++) {
        const int x = 8 * gx + 2 * i;
        a[i] = yuv(ivec2(x, y));
        b[i] = yuv(ivec2(x + 1, y));
        c[i] = yuv(ivec2(x, y + 1));
        d[i] = yuv(ivec2(x + 1, y + 1));
        uv[i] = (a[i].yz + b[i].yz + c[i].yz + d[i].yz) >> 2;
    }
    for (int h = 0; h < 2; h++) {
        const int i = 2 * h, j = i + 1, x = 2 * gx + h;
        put_main(x, y, ivec4(a[i].x, b[i].x, a[j].x, b[j].x));
        put_main(x, y + 1, ivec4(c[i].x, d[i].x, c[j].x, d[j].x));
        put_main(x, H + by, ivec4(uv[i], uv[j]));
        if (v2 == 0) {
            const int r = 16 * (by / 8) + by % 8;
            put_aux(x, r, ivec4(c[i].y, d[i].y, c[j].y, d[j].y));
            put_aux(x, r + 8, ivec4(c[i].z, d[i].z, c[j].z, d[j].z));
            put_aux(x, H + by, ivec4(b[i].yz, b[j].yz));
        }
    }
    if (v2 != 0) {
        // a byte per block: U in the left half, V in the right
        const int right = W / 8;
        put_aux(gx, y, ivec4(b[0].y, b[1].y, b[2].y, b[3].y));
        put_aux(gx, y + 1, ivec4(d[0].y, d[1].y, d[2].y, d[3].y));
        put_aux(right + gx, y, ivec4(b[0].z, b[1].z, b[2].z, b[3].z));
        put_aux(right + gx, y + 1, ivec4(d[0].z, d[1].z, d[2].z, d[3].z));
        put_aux(gx, H + by, ivec4(c[0].y, c[1].y, c[2].y, c[3].y));
        put_aux(right + gx, H + by, ivec4(c[0].z, c[1].z, c[2].z, c[3].z));
    }
}
)";

GLuint compile(GLenum type, std::initializer_list<const char*> parts)
{
    const GLuint s = glCreateShader(type);
    glShaderSource(s, static_cast<GLsizei>(parts.size()), parts.begin(), nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[2048];
        glGetShaderInfoLog(s, sizeof log, nullptr, log);
        LOG_ERR("AVC444 shader: %s", log);
        glDeleteShader(s);
        return 0;
    }
    return s;
}

}  // namespace

Avc444SplitGl::~Avc444SplitGl()
{
    if (program_)
        glDeleteProgram(program_);
    if (sampler_)
        glDeleteSamplers(1, &sampler_);
}

bool Avc444SplitGl::init(bool packed)
{
    packed_ = packed;
    const GLuint cs = compile(GL_COMPUTE_SHADER, {"#version 430\n", kCommon, packed ? kPacked : kBytes});
    if (!cs)
        return false;
    program_ = glCreateProgram();
    glAttachShader(program_, cs);
    glLinkProgram(program_);
    glDeleteShader(cs);
    GLint ok = 0;
    glGetProgramiv(program_, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[2048];
        glGetProgramInfoLog(program_, sizeof log, nullptr, log);
        LOG_ERR("AVC444 program: %s", log);
        return false;
    }
    u_origin_ = glGetUniformLocation(program_, "origin");
    u_size_ = glGetUniformLocation(program_, "size");
    u_aligned_ = glGetUniformLocation(program_, "aligned");
    u_v2_ = glGetUniformLocation(program_, "v2");
    glUseProgram(program_);
    glUniform1i(glGetUniformLocation(program_, "src"), 0);
    glUniform1i(glGetUniformLocation(program_, "main_img"), 0);
    glUniform1i(glGetUniformLocation(program_, "aux_img"), 1);
    glUseProgram(0);
    glGenSamplers(1, &sampler_);
    glSamplerParameteri(sampler_, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glSamplerParameteri(sampler_, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    return glGetError() == GL_NO_ERROR;
}

bool Avc444SplitGl::split(Avc444Version v, GLuint src, int src_x, int src_y, int band_w, int band_h, GLuint main_tex,
                          GLuint aux_tex, int width, int height)
{
    glUseProgram(program_);
    glUniform2i(u_origin_, src_x, src_y);
    glUniform2i(u_size_, band_w, band_h);
    glUniform2i(u_aligned_, width, height);
    glUniform1i(u_v2_, v == Avc444Version::V2 ? 1 : 0);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, src);
    glBindSampler(0, sampler_);
    const GLenum format = packed_ ? GL_RGBA8 : GL_R8;
    glBindImageTexture(0, main_tex, 0, GL_FALSE, 0, GL_WRITE_ONLY, format);
    glBindImageTexture(1, aux_tex, 0, GL_FALSE, 0, GL_WRITE_ONLY, format);
    // 2x2 pixels an invocation (8x2 packed)
    const int columns = packed_ ? (width / 8 + 7) / 8 : (width / 2 + 15) / 16;
    glDispatchCompute(static_cast<GLuint>(columns), static_cast<GLuint>((height / 2 + 7) / 8), 1);
    // the views are read as textures next (NVENC, tests): image writes made visible
    glMemoryBarrier(GL_TEXTURE_FETCH_BARRIER_BIT | GL_TEXTURE_UPDATE_BARRIER_BIT | GL_PIXEL_BUFFER_BARRIER_BIT);
    glBindImageTexture(0, 0, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_R8);
    glBindImageTexture(1, 0, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_R8);
    glBindSampler(0, 0);
    glBindTexture(GL_TEXTURE_2D, 0);
    glUseProgram(0);
    const GLenum e = glGetError();
    if (e != GL_NO_ERROR) {
        LOG_ERR("AVC444 split failed 0x%x", e);
        return false;
    }
    return true;
}

}  // namespace urdp
