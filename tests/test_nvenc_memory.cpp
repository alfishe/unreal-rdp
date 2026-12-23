// SPDX-License-Identifier: GPL-3.0-or-later
// NVENC's video memory, as nvidia-smi shows it for this process:
//
// - the sessions share one CUDA context (nvenc_gl.cpp, cuda_shared): a
//   second session of the process adds its own buffers only, not a context
//   of its own (an OpenGL device session's context inside the driver: 130
//   MiB each on an RTX 5060 Ti, whatever the picture size);
// - that context's limits are set down: the first session, context included,
//   costs less than the context alone at its defaults would;
// - the sessions' memory goes with them.
//
// Sessions of 1280x720 (AVC444, two views a slot): their own buffers are
// ~20 MiB, far below any context. Needs an NVIDIA GPU with NVENC and
// nvidia-smi; skips (77) without them.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <unistd.h>

#include "capture/egl_context.h"
#include "check.h"
#include "encode/nvenc_gl.h"

using namespace urdp;

namespace {

constexpr int kSkip = 77;

// this process's video memory in MiB; -1: not listed or no nvidia-smi
int process_mib()
{
    char cmd[96];
    std::snprintf(cmd, sizeof cmd, "nvidia-smi 2>/dev/null | grep -w %d", static_cast<int>(getpid()));
    FILE* f = popen(cmd, "r");
    if (!f)
        return -1;
    char line[512];
    int mib = -1;
    while (std::fgets(line, sizeof line, f)) {
        char* p = std::strstr(line, "MiB");
        if (!p)
            continue;
        while (p > line && p[-1] != ' ')
            p--;
        mib = std::atoi(p);
    }
    pclose(f);
    return mib;
}

std::unique_ptr<NvencGlEncoder> session()
{
    EncoderConfig cfg;
    cfg.width = 1280;
    cfg.height = 720;
    cfg.avc444 = EncoderConfig::Avc444::V2;
    auto enc = NvencGlEncoder::create(cfg, [](EncodedPicture&&) {});
    glFinish();
    return enc;
}

}  // namespace

int main()
{
    if (std::system("nvidia-smi -L >/dev/null 2>&1") != 0) {
        std::printf("skipped: no nvidia-smi\n");
        return kSkip;
    }
    const char* node = std::getenv("URDP_RENDER_NODE");
    EglContext egl;
    if (!egl.init(node ? std::string(node) : urdp::default_render_node()) || !egl.make_current()) {
        std::printf("skipped: no GPU\n");
        return kSkip;
    }
    glFinish();
    const int base = std::max(process_mib(), 0);
    auto first = session();
    if (!first) {
        std::printf("skipped: no NVENC\n");
        return kSkip;
    }
    const int one = process_mib();
    auto second = session();
    CHECK(second != nullptr);
    const int two = process_mib();
    std::printf("process: %d MiB, one session %d, two %d\n", base, one, two);
    CHECK(one > base && two >= one);
    // no context of its own: its buffers only (~20 MiB)
    CHECK(two - one < 64);
    // the context with its limits down and the session: below the 128 MiB
    // a CUDA context takes at its defaults (RTX 5060 Ti)
    CHECK(one - base < 120);
    second.reset();
    first.reset();
    glFinish();
    const int none = process_mib();
    std::printf("sessions gone: %d MiB\n", none);
    // the buffers go (the driver gives deleted textures back late, some of
    // them); the shared context stays for the process
    CHECK(none < one);
    return test_result();
}
