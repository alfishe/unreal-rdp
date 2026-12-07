// SPDX-License-Identifier: GPL-3.0-or-later
// Decides when the capture side may start encoding another frame.
//
// A frame counts as in flight from the moment it is submitted to the
// encoders until the client acknowledges it. The limit is the number of
// frames that keeps the slower of source and client busy for one base round
// trip, plus one:
//
//   limit = ceil(base_rtt / max(frame_interval, delivery_interval)) + 1
//
// The round trip has two parts. Encoding (submit to sent, on_sent()) is the
// server's own work and varies a lot (an encoder shared with another
// session takes 5 or 20 ms), so it counts with its typical value plus its
// variation (smoothed like TCP's RTT estimate). The rest, from sending to
// the acknowledgement, counts with its smallest recent value: round trips
// measured while frames queue at the client include that queue, so they
// must not feed the limit, or a slow client inflates its own limit without
// bound. To keep that base honest the controller probes: when no frame has
// been sent into an empty pipe for a while, it lets the pipe drain and
// sends one frame alone. Without on_sent() the whole round trip counts with
// its smallest value.
//
// delivery_interval is the spacing of acknowledgements while frames queue
// at the client (their round trip from sending is above the base by more
// than a frame interval), that is, how fast the client actually consumes
// frames. A full pipe without such a queue is full because of the limit,
// and its ack spacing says nothing about the client.
#pragma once

#include <cstdint>
#include <deque>
#include <mutex>

namespace urdp {

class FlowControl
{
public:
    struct Config
    {
        int min_in_flight = 2;
        int max_in_flight = 16;
        uint64_t frame_interval_ns = 7'000'000;    // ~144 Hz
        uint64_t rtt_window_ns = 10'000'000'000;   // base RTT: min over this window
        uint64_t probe_interval_ns = 5'000'000'000;  // max age of an unqueued sample
    };

    explicit FlowControl(Config cfg);

    // True if a new frame may be submitted now.
    bool may_submit() const;
    // Registers a submitted frame and returns its frame id.
    uint32_t on_submit(uint64_t now_ns);
    // frame_id was encoded and handed to the network now. Optional: the
    // round trip from here on (network and client only, no encoding) tells
    // whether frames wait at the client.
    void on_sent(uint32_t frame_id, uint64_t now_ns);
    // The client acknowledged frame_id. Returns false for unknown ids;
    // otherwise stores the frame's round trip in *rtt_ns if given.
    // *net_rtt_ns: from on_sent() to the ack, 0 if on_sent() was not called.
    bool on_ack(uint32_t frame_id, uint64_t now_ns, uint64_t* rtt_ns = nullptr, uint64_t* net_rtt_ns = nullptr);
    // frame_id was never encoded (the encoder failed): no ack comes for it,
    // and nothing it would cover is in flight because of it.
    void forget(uint32_t frame_id);
    // The client stopped acknowledging (SUSPEND_FRAME_ACKNOWLEDGEMENT).
    void set_acks_suspended(bool suspended);
    // Frames sent before a reset are forgotten (new connection, resize).
    void reset();
    // Replaces the configuration and resets.
    void configure(Config cfg);

    int in_flight() const;
    int limit() const;
    uint64_t min_rtt_ns() const;
    // The two parts of base_rtt above; 0 without on_sent().
    uint64_t encode_ns() const;
    uint64_t min_net_rtt_ns() const;
    uint64_t delivery_interval_ns() const;
    bool probing() const;

private:
    struct Sent
    {
        uint32_t id;
        uint64_t sent_ns;
        uint64_t net_ns;  // on_sent(), 0 = not yet
        bool alone;  // nothing else was in flight: the RTT has no queue in it
    };
    struct Sample
    {
        uint64_t at_ns;
        uint64_t rtt_ns;
    };

    void update_limit_locked();
    uint64_t min_rtt_locked() const;
    uint64_t min_net_locked() const;

    Config cfg_;
    mutable std::mutex mx_;
    std::deque<Sent> sent_;
    std::deque<Sample> rtt_;
    std::deque<Sample> net_rtt_;  // from on_sent() to the ack
    uint32_t next_id_ = 1;
    int limit_;
    bool suspended_ = false;
    uint64_t last_alone_ns_ = 0;  // when the last unqueued sample arrived
    bool probing_ = false;
    uint64_t last_ack_ns_ = 0;
    uint64_t delivery_ns_ = 0;  // smoothed per frame ack spacing, 0 = unknown
    uint64_t enc_avg_ns_ = 0;   // submit to sent: smoothed, and its mean deviation
    uint64_t enc_dev_ns_ = 0;
};

}  // namespace urdp
