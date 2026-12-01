// SPDX-License-Identifier: GPL-3.0-or-later
// Sound formats of [MS-RDPEA] the server sends: PCM, G.711 A-law and
// mu-law, IMA (DVI) ADPCM and Microsoft ADPCM (encoded here, no
// libraries), and AAC-LC, MP3 and Opus (vendored libraries, see
// audio_codec_ext.h). Input is interleaved 16-bit PCM.
//
// Bitrates for 48 kHz stereo: PCM 1536 kbit/s, G.711 768, the ADPCMs ~390.
// G.711 keeps about 13 bits of a loud signal (8-bit logarithmic samples);
// the ADPCMs 4 bits per sample, adapting to the signal: fine for speech
// and system sounds, audible on music. AAC, MP3 and Opus at their bitrate
// (128, 192, 128 kbit/s by default) sound like the original to most ears;
// they delay the sound by their look-ahead (AAC ~45 ms, MP3 ~23 ms, Opus
// 2.5 ms), which the timestamps account for.
//
// The ADPCM formats come in blocks of a fixed number of frames
// (samples_per_block(); each block starts afresh, so a lost block does not
// spoil the next). encode() takes whole blocks.
#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>
#include <vector>

namespace urdp {

enum class AudioCodec { Pcm, Alaw, Mulaw, ImaAdpcm, MsAdpcm, Aac, Mp3, Opus };

constexpr AudioCodec kAllAudioCodecs[] = {AudioCodec::Pcm,     AudioCodec::Alaw, AudioCodec::Mulaw,
                                          AudioCodec::ImaAdpcm, AudioCodec::MsAdpcm, AudioCodec::Aac,
                                          AudioCodec::Mp3,     AudioCodec::Opus};

namespace ext {
class Encoder;
class Decoder;
}  // namespace ext

enum : uint16_t {
    kWaveFormatPcm = 0x0001,
    kWaveFormatMsAdpcm = 0x0002,
    kWaveFormatAlaw = 0x0006,
    kWaveFormatMulaw = 0x0007,
    kWaveFormatImaAdpcm = 0x0011,  // WAVE_FORMAT_DVI_ADPCM
    kWaveFormatMp3 = 0x0055,       // WAVE_FORMAT_MPEGLAYER3
    kWaveFormatOpus = 0x704F,      // FreeRDP's
    kWaveFormatAac = 0xA106,       // WAVE_FORMAT_AAC_MS, as FreeRDP uses it
};

// AUDIO_FORMAT ([MS-RDPEA] 2.2.2.1.1), extra = the bytes after cbSize
struct WaveFormat
{
    uint16_t tag = 0;
    uint16_t channels = 0;
    uint32_t rate = 0;
    uint32_t avg_bytes_per_sec = 0;
    uint16_t block_align = 0;
    uint16_t bits = 0;
    std::vector<uint8_t> extra;
};

// "pcm", "alaw", "mulaw", "ima-adpcm", "ms-adpcm", "aac", "mp3", "opus"
std::optional<AudioCodec> audio_codec_by_name(std::string_view name);
const char* audio_codec_name(AudioCodec c);

// The format this server offers for codec c. block_frames: the wanted
// frames per block (ADPCM: rounded to what the format allows). bitrate
// (bit/s) for AAC, MP3, Opus; 0: audio_default_bitrate().
WaveFormat audio_wave_format(AudioCodec c, uint32_t rate, uint16_t channels, uint32_t block_frames,
                             uint32_t bitrate = 0);
uint32_t audio_default_bitrate(AudioCodec c);
// AAC, MP3, Opus: their bitrate is set (the others' follows from the format)
bool audio_codec_has_bitrate(AudioCodec c);

// The codec of a format (a client's), if this server encodes it: 16-bit
// PCM, 8-bit G.711, 4-bit ADPCM with a usable block size.
std::optional<AudioCodec> audio_codec_of(const WaveFormat& f);

// Frames in one block of f: 1 for PCM and G.711, the ADPCM block; 0 for
// the library codecs (AudioEncoder::samples_per_block()).
uint32_t audio_samples_per_block(const WaveFormat& f);

// Which of a client's formats to send in: the server picks among what the
// client takes and refuses nothing it can encode. Stereo formats with a
// codec (audio_codec_of()) only; compressed ones at `rate` and with Wave2
// (they are encoded here) only. In order of preference:
//   want == Pcm: PCM at `rate`,
//     PCM at 44.1 kHz, `want`, any other compressed format;
//   else: `want`, PCM at `rate`, PCM at 44.1 kHz, any other compressed one.
// pick: an index into formats, or -1 (nothing usable); coded: pick is
// compressed (an AudioEncoder makes it); pcm: the PCM fallback (-1: none)
// for an encoder that refuses its format.
struct AudioChoice
{
    int pick = -1;
    bool coded = false;
    int pcm = -1;
};
AudioChoice choose_audio_format(const std::vector<WaveFormat>& formats, bool wave2,
                                AudioCodec want, uint32_t rate, uint16_t channels);

class AudioEncoder
{
public:
    // f must have a codec (audio_codec_of()). block_frames: wanted frames
    // per packet (Opus picks its frame size by it).
    explicit AudioEncoder(const WaveFormat& f, uint32_t block_frames = 480);
    ~AudioEncoder();

    // false if a codec library refused the format
    bool ok() const;

    // frames: a multiple of samples_per_block(). Appends to out. False on
    // an encoder error.
    bool encode(const int16_t* pcm, uint32_t frames, std::vector<uint8_t>* out);

    uint32_t samples_per_block() const { return spb_; }
    AudioCodec codec() const { return codec_; }
    // the encoder's delay in frames (0 for the codecs without look-ahead):
    // a packet made from the block starting at time t holds the sound of
    // t - delay. The decoder's own delay is the client's to add.
    uint32_t delay_frames() const;

private:
    void encode_ima_block(const int16_t* pcm, std::vector<uint8_t>* out);
    void encode_ms_block(const int16_t* pcm, std::vector<uint8_t>* out);

    AudioCodec codec_;
    uint16_t channels_;
    uint32_t spb_;
    uint16_t block_align_;
    int ima_index_[8] = {};  // step index per channel, carried over blocks
    std::unique_ptr<ext::Encoder> ext_;
};

// Decoding, for tests: the server only sends. The stateless formats (PCM,
// G.711, ADPCM), whole blocks:
bool audio_decode(const WaveFormat& f, const uint8_t* data, size_t size, std::vector<int16_t>* out);

// Any format, packet by packet (AAC, MP3, Opus carry state over).
class AudioDecoder
{
public:
    explicit AudioDecoder(const WaveFormat& f);
    ~AudioDecoder();
    bool ok() const { return ok_; }
    bool decode(const uint8_t* data, size_t size, std::vector<int16_t>* out);
    // the decoder's own delay, frames (AudioEncoder::delay_frames() is the
    // encoder's)
    uint32_t delay_frames() const;

private:
    WaveFormat f_;
    bool ok_ = false;
    std::unique_ptr<ext::Decoder> ext_;
};

// G.711, exposed for tests
uint8_t alaw_encode(int16_t s);
int16_t alaw_decode(uint8_t a);
uint8_t mulaw_encode(int16_t s);
int16_t mulaw_decode(uint8_t u);

}  // namespace urdp
