// SPDX-License-Identifier: GPL-3.0-or-later
// What the client says about each frame in its QoE frame acknowledgements
// ([MS-RDPEGFX] 2.2.2.21), gathered per stats period:
//
//  - start->end: from the client taking the Start Frame to taking the End
//    Frame (the frame's PDUs arriving and being processed);
//  - end->screen: from the End Frame to the frame being on screen
//    (decoding, waiting for the display or for the sound, presenting);
//  - one-way delay variation: the client's timestamp (when it took the
//    Start Frame, its own clock) minus when we sent the frame (ours). The
//    clocks are unrelated, so only the part above the period's smallest
//    value means something: how much longer than the best case a frame was
//    under way (queues in the network or at the client).
//
// Not thread-safe; the caller serializes.
#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <vector>

namespace urdp {

class QoeStats
{
public:
    struct Summary
    {
        size_t frames = 0;    // acknowledgements this period
        size_t unmatched = 0;  // of frames we did not (or no longer) know as sent
        double start_end_p50_ms = 0, start_end_p95_ms = 0;
        double end_screen_p50_ms = 0, end_screen_p95_ms = 0, end_screen_max_ms = 0;
        double delay_var_p50_ms = 0, delay_var_p95_ms = 0;
    };

    // A frame went out (its last band)
    void on_sent(uint32_t frame_id, uint64_t now_ns);
    void on_qoe(uint32_t frame_id, uint32_t timestamp_ms, uint16_t start_end_ms, uint16_t end_screen_ms);
    // The period's summary; starts the next one
    Summary take();

    static constexpr size_t kMaxSent = 512;  // frames remembered as sent

private:
    std::map<uint32_t, uint64_t> sent_;  // frame id: ns
    std::vector<uint32_t> sent_order_;   // ids, a ring
    size_t sent_next_ = 0;
    std::optional<uint32_t> last_ts_;
    int64_t ts_ms_ = 0;  // the client's timestamp, unwrapped
    std::vector<double> start_end_, end_screen_, rel_;
    size_t unmatched_ = 0;
};

}  // namespace urdp
