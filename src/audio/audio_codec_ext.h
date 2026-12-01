// SPDX-License-Identifier: GPL-3.0-or-later
// The sound formats that come from codec libraries (3rdparty/): AAC-LC
// (FDK AAC), MP3 (shine to encode, minimp3 to decode) and Opus (libopus).
// Internal to audio_codec.cpp: use AudioEncoder / AudioDecoder.
//
// One packet per block of frames(): AAC 1024 frames, MP3 1152, Opus 2.5 to
// 60 ms. Packets are what FreeRDP sends and takes for these formats: raw
// AAC access units (no ADTS header; the decoder is configured from the
// format), MP3 frames with their headers, Opus packets.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace urdp::ext {

enum class Codec { Aac, Mp3, Opus };

class Encoder
{
public:
    virtual ~Encoder() = default;
    // frames() frames of interleaved PCM -> one packet, appended to out
    // (may be empty while an encoder fills its look-ahead)
    virtual bool encode(const int16_t* pcm, std::vector<uint8_t>* out) = 0;
    uint32_t frames() const { return frames_; }
    // the encoder's own delay (look-ahead), in frames: the packet of the
    // block starting at frame n holds sound from frame n - delay(); the
    // decoder adds its own (Decoder::delay())
    uint32_t delay() const { return delay_; }

protected:
    uint32_t frames_ = 0;
    uint32_t delay_ = 0;
};

class Decoder
{
public:
    virtual ~Decoder() = default;
    // one packet (or, for MP3, frames) -> interleaved PCM appended to out
    virtual bool decode(const uint8_t* data, size_t size, std::vector<int16_t>* out) = 0;
    // the decoder's own delay, in frames: what it puts out of a packet
    // starts this much before the packet's sound (as the library reports
    // it; AAC: known after the first packet)
    uint32_t delay() const { return delay_; }

protected:
    uint32_t delay_ = 0;
};

// nullptr if the library refuses the parameters. block_frames: wanted
// frames per packet (Opus: the largest frame size up to it; the others
// have fixed ones).
std::unique_ptr<Encoder> make_encoder(Codec c, uint32_t rate, uint16_t channels, uint32_t bitrate,
                                      uint32_t block_frames);
std::unique_ptr<Decoder> make_decoder(Codec c, uint32_t rate, uint16_t channels);

bool rate_ok(Codec c, uint32_t rate);

}  // namespace urdp::ext
