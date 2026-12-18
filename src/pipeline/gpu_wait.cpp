// SPDX-License-Identifier: GPL-3.0-or-later
#include "pipeline/gpu_wait.h"

#define GL_GLEXT_PROTOTYPES 1
#include <GL/gl.h>
#include <GL/glext.h>

#include <cstdint>

#include "util/log.h"

namespace urdp {
namespace {

constexpr uint64_t kSlowNs = 50'000'000;
constexpr uint64_t kGiveUpNs = 1'000'000'000;

}  // namespace

bool wait_for_gpu_copies()
{
    GLsync fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    if (!fence) {
        LOG_ERR("no GPU fence (0x%x)", glGetError());
        return false;
    }
    GLenum w = glClientWaitSync(fence, GL_SYNC_FLUSH_COMMANDS_BIT, kSlowNs);
    if (w == GL_TIMEOUT_EXPIRED) {
        LOG_WARN("the GPU is busy: a frame's copy takes longer than 50 ms");
        w = glClientWaitSync(fence, GL_SYNC_FLUSH_COMMANDS_BIT, kGiveUpNs - kSlowNs);
    }
    glDeleteSync(fence);
    if (w == GL_ALREADY_SIGNALED || w == GL_CONDITION_SATISFIED)
        return true;
    LOG_ERR("the GPU did not finish a frame's copy (0x%x)", w);
    return false;
}

}  // namespace urdp
