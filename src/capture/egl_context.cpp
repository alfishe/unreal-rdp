// SPDX-License-Identifier: GPL-3.0-or-later
#include "capture/egl_context.h"

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>

#include <drm_fourcc.h>
#include <gbm.h>

#include "util/log.h"

namespace urdp {

std::string default_render_node(std::string* driver)
{
    std::string first, first_driver;
    for (int i = 128; i < 192; i++) {
        const std::string name = "renderD" + std::to_string(i);
        const std::string node = "/dev/dri/" + name;
        if (access(node.c_str(), R_OK | W_OK) != 0)
            continue;
        char link[512];
        const ssize_t n = readlink(("/sys/class/drm/" + name + "/device/driver").c_str(), link, sizeof link - 1);
        std::string drv;
        if (n > 0) {
            link[n] = 0;
            const char* slash = std::strrchr(link, '/');
            drv = slash ? slash + 1 : link;
        }
        if (drv == "nvidia") {
            if (driver)
                *driver = drv;
            return node;
        }
        if (first.empty()) {
            first = node;
            first_driver = drv;
        }
    }
    if (driver)
        *driver = first_driver;
    return first.empty() ? "/dev/dri/renderD128" : first;
}

EglContext::~EglContext()
{
    if (dpy_ != EGL_NO_DISPLAY) {
        eglMakeCurrent(dpy_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (ctx_ != EGL_NO_CONTEXT)
            eglDestroyContext(dpy_, ctx_);
        eglTerminate(dpy_);
    }
    if (gbm_)
        gbm_device_destroy(gbm_);
    if (drm_fd_ >= 0)
        close(drm_fd_);
}

bool EglContext::init(const std::string& render_node)
{
    drm_fd_ = open(render_node.c_str(), O_RDWR | O_CLOEXEC);
    if (drm_fd_ < 0) {
        LOG_ERR("open %s: %s", render_node.c_str(), strerror(errno));
        return false;
    }
    gbm_ = gbm_create_device(drm_fd_);
    if (!gbm_) {
        LOG_ERR("gbm_create_device failed");
        return false;
    }
    dpy_ = eglGetPlatformDisplay(EGL_PLATFORM_GBM_KHR, gbm_, nullptr);
    EGLint major = 0;
    EGLint minor = 0;
    if (dpy_ == EGL_NO_DISPLAY || !eglInitialize(dpy_, &major, &minor)) {
        LOG_ERR("eglInitialize failed 0x%x", eglGetError());
        return false;
    }
    const char* exts = eglQueryString(dpy_, EGL_EXTENSIONS);
    if (!exts || !strstr(exts, "EGL_EXT_image_dma_buf_import_modifiers")) {
        LOG_ERR("EGL lacks EGL_EXT_image_dma_buf_import_modifiers");
        return false;
    }
    create_image_ = reinterpret_cast<PFNEGLCREATEIMAGEKHRPROC>(eglGetProcAddress("eglCreateImageKHR"));
    destroy_image_ = reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(eglGetProcAddress("eglDestroyImageKHR"));
    auto query_modifiers = reinterpret_cast<PFNEGLQUERYDMABUFMODIFIERSEXTPROC>(
        eglGetProcAddress("eglQueryDmaBufModifiersEXT"));
    image_target_tex_ = reinterpret_cast<PFNGLEGLIMAGETARGETTEXTURE2DOESPROC>(
        eglGetProcAddress("glEGLImageTargetTexture2DOES"));
    if (!create_image_ || !destroy_image_ || !query_modifiers || !image_target_tex_) {
        LOG_ERR("missing EGL entry points");
        return false;
    }

    EGLint n = 0;
    query_modifiers(dpy_, DRM_FORMAT_XRGB8888, 0, nullptr, nullptr, &n);
    std::vector<EGLuint64KHR> mods(static_cast<size_t>(n));
    std::vector<EGLBoolean> external_only(static_cast<size_t>(n));
    query_modifiers(dpy_, DRM_FORMAT_XRGB8888, n, mods.data(), external_only.data(), &n);
    for (EGLint i = 0; i < n; i++)
        if (!external_only[static_cast<size_t>(i)])
            modifiers_.push_back(mods[static_cast<size_t>(i)]);
    if (modifiers_.empty()) {
        LOG_ERR("no importable XRGB8888 modifiers");
        return false;
    }

    if (!eglBindAPI(EGL_OPENGL_API))
        return false;
    static const EGLint ctx_attr[] = {EGL_NONE};
    ctx_ = eglCreateContext(dpy_, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, ctx_attr);
    if (ctx_ == EGL_NO_CONTEXT) {
        LOG_ERR("eglCreateContext failed 0x%x", eglGetError());
        return false;
    }
    LOG_INFO("EGL %d.%d %s on %s, %zu importable modifiers", major, minor,
             eglQueryString(dpy_, EGL_VENDOR), render_node.c_str(), modifiers_.size());
    return true;
}

bool EglContext::make_current()
{
    if (eglGetCurrentContext() == ctx_)
        return true;
    if (!eglMakeCurrent(dpy_, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx_)) {
        LOG_ERR("eglMakeCurrent failed 0x%x", eglGetError());
        return false;
    }
    return true;
}

void EglContext::release_current()
{
    if (eglGetCurrentContext() == ctx_)
        eglMakeCurrent(dpy_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
}

bool EglContext::import(const DmaBufPlane& plane, int width, int height, uint64_t modifier,
                        EGLImage* image, GLuint* tex)
{
    // ARGB has the same bytes as XRGB and gives an RGBA8 texture that is
    // blit compatible with the encoder textures; the encoder ignores alpha.
    const EGLint attr[] = {
        EGL_WIDTH, width,
        EGL_HEIGHT, height,
        EGL_LINUX_DRM_FOURCC_EXT, static_cast<EGLint>(DRM_FORMAT_ARGB8888),
        EGL_DMA_BUF_PLANE0_FD_EXT, plane.fd,
        EGL_DMA_BUF_PLANE0_OFFSET_EXT, static_cast<EGLint>(plane.offset),
        EGL_DMA_BUF_PLANE0_PITCH_EXT, static_cast<EGLint>(plane.stride),
        EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, static_cast<EGLint>(modifier & 0xffffffffu),
        EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT, static_cast<EGLint>(modifier >> 32),
        EGL_NONE,
    };
    *image = create_image_(dpy_, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr, attr);
    if (*image == EGL_NO_IMAGE_KHR) {
        LOG_ERR("eglCreateImage(dma-buf) failed 0x%x", eglGetError());
        return false;
    }
    glGenTextures(1, tex);
    glBindTexture(GL_TEXTURE_2D, *tex);
    image_target_tex_(GL_TEXTURE_2D, *image);
    glBindTexture(GL_TEXTURE_2D, 0);
    return true;
}

void EglContext::destroy_texture(EGLImage image, GLuint tex)
{
    if (tex)
        glDeleteTextures(1, &tex);
    if (image != EGL_NO_IMAGE_KHR)
        destroy_image_(dpy_, image);
}

std::string EglContext::renderer() const
{
    const auto* r = reinterpret_cast<const char*>(glGetString(GL_RENDERER));
    return r ? r : "?";
}

}  // namespace urdp
