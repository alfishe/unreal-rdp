// SPDX-License-Identifier: GPL-3.0-or-later
#include "pipeline/flow_control.h"

#include <algorithm>

namespace urdp {

FlowControl::FlowControl(Config cfg) : cfg_(cfg), limit_(cfg.min_in_flight) {}

bool FlowControl::may_submit() const
{
    std::lock_guard lk(mx_);
    if (suspended_)
        return true;
    if (probing_)
        return sent_.empty();
    return static_cast<int>(sent_.size()) < limit_;
}

uint32_t FlowControl::on_submit(uint64_t now_ns)
{
    std::lock_guard lk(mx_);
    const uint32_t id = next_id_++;
    if (next_id_ == 0xFFFFFFFFu)  // reserved for SUSPEND_FRAME_ACKNOWLEDGEMENT
        next_id_ = 1;
    if (suspended_)
        return id;
    if (!probing_ && last_alone_ns_ != 0 && !sent_.empty() &&
        now_ns - last_alone_ns_ > cfg_.probe_interval_ns)
        probing_ = true;  // stop adding frames until the pipe is empty
    sent_.push_back({id, now_ns, 0, sent_.empty()});
    return id;
}

void FlowControl::on_sent(uint32_t frame_id, uint64_t now_ns)
{
    std::lock_guard lk(mx_);
    for (auto& s : sent_)
        if (s.id == frame_id) {
            if (s.net_ns || now_ns < s.sent_ns)
                return;
            s.net_ns = now_ns;
            const uint64_t enc = now_ns - s.sent_ns;
            if (enc_avg_ns_ == 0) {
                enc_avg_ns_ = enc;
                enc_dev_ns_ = enc / 2;
            } else {
                const uint64_t diff = enc > enc_avg_ns_ ? enc - enc_avg_ns_ : enc_avg_ns_ - enc;
                enc_dev_ns_ = (enc_dev_ns_ * 3 + diff) / 4;
                enc_avg_ns_ = (enc_avg_ns_ * 7 + enc) / 8;
            }
            return;
        }
}

void FlowControl::forget(uint32_t frame_id)
{
    std::lock_guard lk(mx_);
    auto it = std::find_if(sent_.begin(), sent_.end(),
                           [frame_id](const Sent& s) { return s.id == frame_id; });
    if (it != sent_.end())
        sent_.erase(it);
}

bool FlowControl::on_ack(uint32_t frame_id, uint64_t now_ns, uint64_t* rtt_ns, uint64_t* net_rtt_ns)
{
    std::lock_guard lk(mx_);
    // Acks arrive in order; an ack also covers every older frame.
    auto it = std::find_if(sent_.begin(), sent_.end(),
                           [frame_id](const Sent& s) { return s.id == frame_id; });
    if (it == sent_.end())
        return false;
    const auto covered = static_cast<uint64_t>(it - sent_.begin() + 1);
    const bool full = !probing_ && static_cast<int>(sent_.size()) >= limit_;
    const uint64_t net = it->net_ns && now_ns > it->net_ns ? now_ns - it->net_ns : 0;
    // with sending times known: did this frame wait at the client?
    const uint64_t net_base = min_net_locked();
    const bool known = net != 0 && net_base != 0;
    const bool queued = known && net > net_base + cfg_.frame_interval_ns;
    if (full && (queued || !known) && last_ack_ns_ != 0 && now_ns > last_ack_ns_) {
        const uint64_t spacing = (now_ns - last_ack_ns_) / covered;
        delivery_ns_ = delivery_ns_ == 0 ? spacing : (delivery_ns_ * 7 + spacing) / 8;
    } else if (known && !queued) {
        // the client was idle when this frame came: it may be faster than
        // the last queue showed; slowly, as frames that come after a long
        // encode find it idle even when it is slow
        delivery_ns_ = delivery_ns_ * 31 / 32;
    }
    last_ack_ns_ = now_ns;
    if (net)
        net_rtt_.push_back({now_ns, net});
    rtt_.push_back({now_ns, now_ns - it->sent_ns});
    if (rtt_ns)
        *rtt_ns = now_ns - it->sent_ns;
    if (net_rtt_ns)
        *net_rtt_ns = it->net_ns && now_ns > it->net_ns ? now_ns - it->net_ns : 0;
    if (it->alone) {
        last_alone_ns_ = now_ns;
        probing_ = false;
    }
    sent_.erase(sent_.begin(), it + 1);
    while (!rtt_.empty() && now_ns - rtt_.front().at_ns > cfg_.rtt_window_ns)
        rtt_.pop_front();
    while (!net_rtt_.empty() && now_ns - net_rtt_.front().at_ns > cfg_.rtt_window_ns)
        net_rtt_.pop_front();
    update_limit_locked();
    return true;
}

void FlowControl::set_acks_suspended(bool suspended)
{
    std::lock_guard lk(mx_);
    suspended_ = suspended;
    if (suspended) {
        sent_.clear();
        probing_ = false;
    }
}

void FlowControl::reset()
{
    std::lock_guard lk(mx_);
    sent_.clear();
    rtt_.clear();
    net_rtt_.clear();
    enc_avg_ns_ = enc_dev_ns_ = 0;
    limit_ = cfg_.min_in_flight;
    last_alone_ns_ = 0;
    probing_ = false;
    last_ack_ns_ = 0;
    delivery_ns_ = 0;
}

void FlowControl::configure(Config cfg)
{
    {
        std::lock_guard lk(mx_);
        cfg_ = cfg;
    }
    reset();
}

int FlowControl::in_flight() const
{
    std::lock_guard lk(mx_);
    return static_cast<int>(sent_.size());
}

int FlowControl::limit() const
{
    std::lock_guard lk(mx_);
    return limit_;
}

uint64_t FlowControl::min_rtt_ns() const
{
    std::lock_guard lk(mx_);
    return min_rtt_locked();
}

uint64_t FlowControl::delivery_interval_ns() const
{
    std::lock_guard lk(mx_);
    return delivery_ns_;
}

uint64_t FlowControl::encode_ns() const
{
    std::lock_guard lk(mx_);
    return enc_avg_ns_ + 2 * enc_dev_ns_;
}

uint64_t FlowControl::min_net_rtt_ns() const
{
    std::lock_guard lk(mx_);
    return min_net_locked();
}

bool FlowControl::probing() const
{
    std::lock_guard lk(mx_);
    return probing_;
}

uint64_t FlowControl::min_rtt_locked() const
{
    uint64_t best = 0;
    for (const auto& s : rtt_)
        if (best == 0 || s.rtt_ns < best)
            best = s.rtt_ns;
    return best;
}

uint64_t FlowControl::min_net_locked() const
{
    uint64_t best = 0;
    for (const auto& s : net_rtt_)
        if (best == 0 || s.rtt_ns < best)
            best = s.rtt_ns;
    return best;
}

void FlowControl::update_limit_locked()
{
    const uint64_t net = min_net_locked();
    const uint64_t base = net ? enc_avg_ns_ + 2 * enc_dev_ns_ + net : min_rtt_locked();
    const uint64_t iv = std::max<uint64_t>({cfg_.frame_interval_ns, delivery_ns_, 1});
    // One frame of slack keeps the pipe busy while the source sets the pace.
    // When the client is the bottleneck its own decode time is in the base
    // already: the slack would only wait at the client, one frame of latency.
    const bool client_bound = delivery_ns_ > cfg_.frame_interval_ns;
    const int want = static_cast<int>((base + iv - 1) / iv) + (client_bound ? 0 : 1);
    limit_ = std::clamp(want, cfg_.min_in_flight, cfg_.max_in_flight);
}

}  // namespace urdp
