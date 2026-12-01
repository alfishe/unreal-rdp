// SPDX-License-Identifier: GPL-3.0-or-later
// libFuzzer target: pipeline/qoe_stats with any sequence of sent frames and
// QoE acknowledgements (any ids, timestamps that jump and wrap, any
// differences), as a client may send them. Checks: no crash (ASan/UBSan),
// memory stays bounded, the summary is sane.
// Build: tests/fuzz/README.md.
#include <cmath>
#include <cstdint>
#include <cstring>

#include "pipeline/qoe_stats.h"

using namespace urdp;

#define MUST(c)               \
    do {                      \
        if (!(c))             \
            __builtin_trap(); \
    } while (0)

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size)
{
    QoeStats q;
    uint64_t now = 0;
    size_t qoes = 0;
    while (size >= 9) {
        uint32_t id, ts;
        uint16_t a;
        std::memcpy(&id, data + 1, 4);
        std::memcpy(&ts, data + 5, 4);
        std::memcpy(&a, data + 3, 2);
        if (data[0] & 1) {
            now += static_cast<uint64_t>(ts) * 1000;  // time goes forward
            q.on_sent(id % 4096, now);
        } else {
            q.on_qoe(id % 4096, ts, a, static_cast<uint16_t>(a ^ data[0]));
            qoes++;
        }
        if ((data[0] & 0xF0) == 0xF0) {
            const auto s = q.take();
            MUST(s.frames == qoes);
            MUST(s.unmatched <= s.frames);
            for (double v : {s.start_end_p50_ms, s.start_end_p95_ms, s.end_screen_p50_ms, s.end_screen_p95_ms,
                             s.end_screen_max_ms, s.delay_var_p50_ms, s.delay_var_p95_ms})
                MUST(std::isfinite(v) && v >= 0);
            MUST(s.start_end_p50_ms <= s.start_end_p95_ms && s.end_screen_p95_ms <= s.end_screen_max_ms);
            MUST(s.delay_var_p50_ms <= s.delay_var_p95_ms);
            qoes = 0;
        }
        data += 9;
        size -= 9;
    }
    return 0;
}
