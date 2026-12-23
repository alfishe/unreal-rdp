// SPDX-License-Identifier: GPL-3.0-or-later
// EGL display on a DRM render node plus a surfaceless desktop GL context.
// GL is only used to wrap compositor DMA-BUFs as textures and to copy them
// into encoder owned textures inside VRAM; nothing is rendered.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#define GL_GLEXT_PROTOTYPES 1
#include <GL/gl.h>
#include <GL/glext.h>

struct gbm_device;

namespace urdp {

// The render node to work on when none is given: NVIDIA's if there is one
// (NVENC encodes only from a GL context on NVIDIA's device, and on a
// machine with an integrated GPU too, a laptop, that one is usually not
// renderD128), else the first one. *driver: its kernel driver ("nvidia",
// "i915", ...; empty if unknown).
std::string default_render_node(std::string* driver = nullptr);

struct DmaBufPlane
{
    int fd = -1;
    uint32_t offset = 0;
    uint32_t stride = 0;
};

class EglContext
{
public:
    EglContext() = default;
    ~EglContext();
    EglContext(const EglContext&) = delete;
    EglContext& operator=(const EglContext&) = delete;

    bool init(const std::string& render_node);
    // Binds the context to the calling thread.
    bool make_current();
    // This thread ends: a context current in it could never be freed.
    void release_current();

    // Modifiers of XRGB8888 that can be imported as a regular 2D texture.
    const std::vector<uint64_t>& modifiers() const { return modifiers_; }

    // Wraps a single plane XRGB8888 DMA-BUF; no pixels are copied.
    // Returns false on failure. Release with destroy_texture().
    bool import(const DmaBufPlane& plane, int width, int height, uint64_t modifier,
                EGLImage* image, GLuint* tex);
    void destroy_texture(EGLImage image, GLuint tex);

    std::string renderer() const;

private:
    int drm_fd_ = -1;
    gbm_device* gbm_ = nullptr;
    EGLDisplay dpy_ = EGL_NO_DISPLAY;
    EGLContext ctx_ = EGL_NO_CONTEXT;
    PFNEGLCREATEIMAGEKHRPROC create_image_ = nullptr;
    PFNEGLDESTROYIMAGEKHRPROC destroy_image_ = nullptr;
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC image_target_tex_ = nullptr;
    std::vector<uint64_t> modifiers_;
};

}  // namespace urdp
