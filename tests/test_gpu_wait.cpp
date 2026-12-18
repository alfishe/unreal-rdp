// SPDX-License-Identifier: GPL-3.0-or-later
// wait_for_gpu_copies() against a GL of its own (no GPU needed): a busy GPU
// is waited for past the first 50 ms, a copy that never finishes or a failed
// wait is reported, and no fence leaks.
#define GL_GLEXT_PROTOTYPES 1
#include <GL/gl.h>
#include <GL/glext.h>

#include <cstdint>

#include "check.h"
#include "pipeline/gpu_wait.h"

namespace {

uint64_t g_busy_ns = 0;    // what the GPU still needs
uint64_t g_waited_ns = 0;  // by the last wait_for_gpu_copies()
bool g_wait_fails = false, g_no_fence = false;
int g_fences = 0;
int g_object = 0;

bool wait(uint64_t busy_ns)
{
    g_busy_ns = busy_ns;
    g_waited_ns = 0;
    return urdp::wait_for_gpu_copies();
}

}  // namespace

extern "C" {

GLsync glFenceSync(GLenum, GLbitfield)
{
    if (g_no_fence)
        return nullptr;
    g_fences++;
    return reinterpret_cast<GLsync>(&g_object);
}

GLenum glClientWaitSync(GLsync, GLbitfield, GLuint64 timeout)
{
    if (g_wait_fails)
        return GL_WAIT_FAILED;
    if (g_busy_ns == 0)
        return GL_ALREADY_SIGNALED;
    if (g_busy_ns > timeout) {
        g_busy_ns -= timeout;
        g_waited_ns += timeout;
        return GL_TIMEOUT_EXPIRED;
    }
    g_waited_ns += g_busy_ns;
    g_busy_ns = 0;
    return GL_CONDITION_SATISFIED;
}

void glDeleteSync(GLsync) { g_fences--; }

GLenum glGetError() { return GL_NO_ERROR; }

}  // extern "C"

int main()
{
    CHECK(wait(0));
    CHECK(wait(1'000'000));
    // busy for longer than the first wait: waited for to its end
    CHECK(wait(200'000'000));
    CHECK_EQ(g_waited_ns, uint64_t{200'000'000});
    CHECK(wait(999'000'000));
    // hung: given up after a second
    CHECK(!wait(60'000'000'000));
    CHECK_EQ(g_waited_ns, uint64_t{1'000'000'000});
    g_wait_fails = true;
    CHECK(!wait(0));
    g_wait_fails = false;
    g_no_fence = true;
    CHECK(!wait(0));
    CHECK_EQ(g_fences, 0);
    return test_result();
}
