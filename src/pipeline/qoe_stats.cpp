// SPDX-License-Identifier: GPL-3.0-or-later
#include "pipeline/qoe_stats.h"

#include <algorithm>

namespace urdp {

namespace {

double pct(std::vector<double> v, double p)
{
    if (v.empty())
        return 0;
    std::sort(v.begin(), v.end());
    const size_t i = std::min(v.size() - 1, static_cast<size_t>(p * static_cast<double>(v.size() - 1) + 0.5));
    return v[i];
}

}  // namespace

void QoeStats::on_sent(uint32_t frame_id, uint64_t now_ns)
{
    // a ring of the ids, so a frame never acknowledged is forgotten in time
    if (sent_order_.size() < kMaxSent) {
        sent_order_.push_back(frame_id);
    } else {
        const uint32_t old = sent_order_[sent_next_];
        if (const auto it = sent_.find(old); it != sent_.end())
            sent_.erase(it);
        sent_order_[sent_next_] = frame_id;
        sent_next_ = (sent_next_ + 1) % kMaxSent;
    }
    sent_[frame_id] = now_ns;
}

void QoeStats::on_qoe(uint32_t frame_id, uint32_t timestamp_ms, uint16_t start_end_ms, uint16_t end_screen_ms)
{
    // the timestamp wraps at 32 bits; the server handles that (2.2.2.21)
    if (last_ts_)
        ts_ms_ += static_cast<int32_t>(timestamp_ms - *last_ts_);
    else
        ts_ms_ = timestamp_ms;
    last_ts_ = timestamp_ms;

    start_end_.push_back(start_end_ms);
    end_screen_.push_back(end_screen_ms);
    const auto it = sent_.find(frame_id);
    if (it == sent_.end()) {
        unmatched_++;
        return;
    }
    rel_.push_back(static_cast<double>(ts_ms_) - static_cast<double>(it->second) / 1e6);
    sent_.erase(it);  // once
}

QoeStats::Summary QoeStats::take()
{
    Summary s;
    s.frames = start_end_.size();
    s.unmatched = unmatched_;
    s.start_end_p50_ms = pct(start_end_, 0.5);
    s.start_end_p95_ms = pct(start_end_, 0.95);
    s.end_screen_p50_ms = pct(end_screen_, 0.5);
    s.end_screen_p95_ms = pct(end_screen_, 0.95);
    s.end_screen_max_ms = end_screen_.empty() ? 0 : *std::max_element(end_screen_.begin(), end_screen_.end());
    if (!rel_.empty()) {
        const double base = *std::min_element(rel_.begin(), rel_.end());
        for (double& r : rel_)
            r -= base;
        s.delay_var_p50_ms = pct(rel_, 0.5);
        s.delay_var_p95_ms = pct(rel_, 0.95);
    }
    start_end_.clear();
    end_screen_.clear();
    rel_.clear();
    unmatched_ = 0;
    return s;
}

}  // namespace urdp
