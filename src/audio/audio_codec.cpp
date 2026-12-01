// SPDX-License-Identifier: GPL-3.0-or-later
#include "audio/audio_codec.h"

#include "audio/audio_codec_ext.h"

#include <algorithm>
#include <climits>
#include <cstdlib>

namespace urdp {

namespace {

// ---- G.711 (ITU-T G.711; the classic bit-twiddling formulation) ----

constexpr int kMulawBias = 0x84;
constexpr int kMulawClip = 32635;

int seg_of(int v)  // position of the highest set bit above bit 7, 0..7
{
    int seg = 0;
    for (v >>= 8; v && seg < 7; v >>= 1)
        seg++;
    return seg;
}

// ---- IMA ADPCM ----

constexpr int kImaSteps[89] = {
    7,     8,     9,     10,    11,    12,    13,    14,    16,    17,    19,    21,    23,    25,    28,
    31,    34,    37,    41,    45,    50,    55,    60,    66,    73,    80,    88,    97,    107,   118,
    130,   143,   157,   173,   190,   209,   230,   253,   279,   307,   337,   371,   408,   449,   494,
    544,   598,   658,   724,   796,   876,   963,   1060,  1166,  1282,  1411,  1552,  1707,  1878,  2066,
    2272,  2499,  2749,  3024,  3327,  3660,  4026,  4428,  4871,  5358,  5894,  6484,  7132,  7845,  8630,
    9493,  10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767};
constexpr int kImaIndex[8] = {-1, -1, -1, -1, 2, 4, 6, 8};

struct ImaState
{
    int pred = 0;
    int index = 0;
};

int ima_expand(ImaState* s, int nibble)
{
    const int step = kImaSteps[s->index];
    int diff = step >> 3;
    if (nibble & 4)
        diff += step;
    if (nibble & 2)
        diff += step >> 1;
    if (nibble & 1)
        diff += step >> 2;
    s->pred = std::clamp(nibble & 8 ? s->pred - diff : s->pred + diff, -32768, 32767);
    s->index = std::clamp(s->index + kImaIndex[nibble & 7], 0, 88);
    return s->pred;
}

int ima_compress(ImaState* s, int sample)
{
    const int step = kImaSteps[s->index];
    int diff = sample - s->pred;
    int nibble = 0;
    if (diff < 0) {
        nibble = 8;
        diff = -diff;
    }
    // the bits as the decoder adds them: step, step/2, step/4
    int mask = 4;
    int st = step;
    for (int i = 0; i < 3; i++) {
        if (diff >= st) {
            nibble |= mask;
            diff -= st;
        }
        st >>= 1;
        mask >>= 1;
    }
    ima_expand(s, nibble);  // the decoder's state, exactly
    return nibble;
}

// ---- Microsoft ADPCM ----

constexpr int kMsCoef1[7] = {256, 512, 0, 192, 240, 460, 392};
constexpr int kMsCoef2[7] = {0, -256, 0, 64, 0, -208, -232};
constexpr int kMsAdapt[16] = {230, 230, 230, 230, 307, 409, 512, 614, 768, 614, 512, 409, 307, 230, 230, 230};

struct MsState
{
    int pred = 0;  // coefficient set
    int delta = 16;
    int s1 = 0;  // the newest sample
    int s2 = 0;  // the one before
};

int ms_expand(MsState* s, int nibble)
{
    const int signed_n = nibble >= 8 ? nibble - 16 : nibble;
    const int predict = (s->s1 * kMsCoef1[s->pred] + s->s2 * kMsCoef2[s->pred]) / 256;
    const int sample = std::clamp(predict + signed_n * s->delta, -32768, 32767);
    s->s2 = s->s1;
    s->s1 = sample;
    s->delta = std::max(16, (kMsAdapt[nibble] * s->delta) / 256);
    return sample;
}

int ms_compress(MsState* s, int sample)
{
    const int predict = (s->s1 * kMsCoef1[s->pred] + s->s2 * kMsCoef2[s->pred]) / 256;
    const int err = sample - predict;
    // nearest step, rounded
    int n = err >= 0 ? (err + s->delta / 2) / s->delta : -((-err + s->delta / 2) / s->delta);
    n = std::clamp(n, -8, 7);
    const int nibble = n & 0x0F;
    ms_expand(s, nibble);
    return nibble;
}

void put16(std::vector<uint8_t>* out, int v)
{
    out->push_back(static_cast<uint8_t>(v & 0xFF));
    out->push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
}

int get16(const uint8_t* p)
{
    return static_cast<int16_t>(static_cast<uint16_t>(p[0] | (p[1] << 8)));
}

uint32_t get_spb(const WaveFormat& f)
{
    if (f.extra.size() < 2)
        return 0;
    return static_cast<uint32_t>(f.extra[0] | (f.extra[1] << 8));
}

// the block size a format with spb frames per block must have
uint32_t ima_block_align(uint32_t spb, uint32_t ch)
{
    return 4 * ch + (spb - 1) / 8 * 4 * ch;
}

uint32_t ms_block_align(uint32_t spb, uint32_t ch)
{
    return 7 * ch + ((spb - 2) * ch + 1) / 2;
}

}  // namespace

uint8_t alaw_encode(int16_t s)
{
    int v = s;
    int mask = 0xD5;  // sign bit set: positive
    if (v < 0) {
        mask = 0x55;
        v = -v - 1;  // one's complement, so -32768 fits
    }
    v = std::min(v, 32767);
    const int seg = seg_of(v);
    int a = seg << 4;
    a |= seg < 2 ? (v >> 4) & 0x0F : (v >> (seg + 3)) & 0x0F;
    return static_cast<uint8_t>(a ^ mask);
}

int16_t alaw_decode(uint8_t a)
{
    a ^= 0x55;
    int t = (a & 0x0F) << 4;
    const int seg = (a & 0x70) >> 4;
    switch (seg) {
    case 0: t += 8; break;
    case 1: t += 0x108; break;
    default: t = (t + 0x108) << (seg - 1); break;
    }
    return static_cast<int16_t>(a & 0x80 ? t : -t);
}

uint8_t mulaw_encode(int16_t s)
{
    int v = s;
    int mask = 0xFF;
    if (v < 0) {
        v = -v;
        mask = 0x7F;
    }
    v = std::min(v, kMulawClip) + kMulawBias;
    int seg = 0;
    for (int t = v >> 7; t > 1 && seg < 7; t >>= 1)
        seg++;
    const int u = (seg << 4) | ((v >> (seg + 3)) & 0x0F);
    return static_cast<uint8_t>(u ^ mask);
}

int16_t mulaw_decode(uint8_t u)
{
    u = static_cast<uint8_t>(~u);
    int t = ((u & 0x0F) << 3) + kMulawBias;
    t <<= (u & 0x70) >> 4;
    return static_cast<int16_t>(u & 0x80 ? kMulawBias - t : t - kMulawBias);
}

std::optional<AudioCodec> audio_codec_by_name(std::string_view name)
{
    for (AudioCodec c : kAllAudioCodecs)
        if (name == audio_codec_name(c))
            return c;
    return std::nullopt;
}

const char* audio_codec_name(AudioCodec c)
{
    switch (c) {
    case AudioCodec::Pcm: return "pcm";
    case AudioCodec::Alaw: return "alaw";
    case AudioCodec::Mulaw: return "mulaw";
    case AudioCodec::ImaAdpcm: return "ima-adpcm";
    case AudioCodec::MsAdpcm: return "ms-adpcm";
    case AudioCodec::Aac: return "aac";
    case AudioCodec::Mp3: return "mp3";
    case AudioCodec::Opus: return "opus";
    }
    return "?";
}

uint32_t audio_default_bitrate(AudioCodec c)
{
    switch (c) {
    case AudioCodec::Aac: return 128000;
    case AudioCodec::Mp3: return 192000;  // shine has no psychoacoustics: more bits
    case AudioCodec::Opus: return 128000;
    default: return 0;
    }
}

bool audio_codec_has_bitrate(AudioCodec c)
{
    return c == AudioCodec::Aac || c == AudioCodec::Mp3 || c == AudioCodec::Opus;
}

WaveFormat audio_wave_format(AudioCodec c, uint32_t rate, uint16_t channels, uint32_t block_frames,
                             uint32_t bitrate)
{
    WaveFormat f;
    f.channels = channels;
    f.rate = rate;
    switch (c) {
    case AudioCodec::Pcm:
        f.tag = kWaveFormatPcm;
        f.bits = 16;
        f.block_align = static_cast<uint16_t>(2 * channels);
        break;
    case AudioCodec::Alaw:
    case AudioCodec::Mulaw:
        f.tag = c == AudioCodec::Alaw ? kWaveFormatAlaw : kWaveFormatMulaw;
        f.bits = 8;
        f.block_align = channels;
        break;
    case AudioCodec::ImaAdpcm: {
        // 1 + a multiple of 8 frames, as close to block_frames as that goes
        const uint32_t spb = std::max<uint32_t>(9, (block_frames + 3) / 8 * 8 + 1);
        f.tag = kWaveFormatImaAdpcm;
        f.bits = 4;
        f.block_align = static_cast<uint16_t>(ima_block_align(spb, channels));
        f.extra = {static_cast<uint8_t>(spb & 0xFF), static_cast<uint8_t>(spb >> 8)};
        break;
    }
    case AudioCodec::MsAdpcm: {
        // 2 + an even number of frames (mono packs two per byte)
        const uint32_t spb = std::max<uint32_t>(4, block_frames / 2 * 2);
        f.tag = kWaveFormatMsAdpcm;
        f.bits = 4;
        f.block_align = static_cast<uint16_t>(ms_block_align(spb, channels));
        f.extra = {static_cast<uint8_t>(spb & 0xFF), static_cast<uint8_t>(spb >> 8), 7, 0};
        for (int i = 0; i < 7; i++) {
            f.extra.push_back(static_cast<uint8_t>(kMsCoef1[i] & 0xFF));
            f.extra.push_back(static_cast<uint8_t>((kMsCoef1[i] >> 8) & 0xFF));
            f.extra.push_back(static_cast<uint8_t>(kMsCoef2[i] & 0xFF));
            f.extra.push_back(static_cast<uint8_t>((kMsCoef2[i] >> 8) & 0xFF));
        }
        break;
    }
    case AudioCodec::Aac:
    case AudioCodec::Mp3:
    case AudioCodec::Opus:
        // as FreeRDP describes them: the bitrate, nothing more
        f.tag = c == AudioCodec::Aac ? kWaveFormatAac : c == AudioCodec::Mp3 ? kWaveFormatMp3 : kWaveFormatOpus;
        f.bits = 16;
        f.block_align = static_cast<uint16_t>(2 * channels);
        f.avg_bytes_per_sec = (bitrate ? bitrate : audio_default_bitrate(c)) / 8;
        return f;
    }
    const uint32_t spb = audio_samples_per_block(f);
    f.avg_bytes_per_sec = spb ? static_cast<uint32_t>(static_cast<uint64_t>(rate) * f.block_align / spb) : 0;
    return f;
}

std::optional<AudioCodec> audio_codec_of(const WaveFormat& f)
{
    if (f.channels < 1 || f.channels > 8 || f.rate == 0)
        return std::nullopt;
    switch (f.tag) {
    case kWaveFormatPcm:
        if (f.bits == 16 && f.block_align == 2 * f.channels)
            return AudioCodec::Pcm;
        return std::nullopt;
    case kWaveFormatAlaw:
    case kWaveFormatMulaw:
        if (f.bits == 8 && f.block_align == f.channels)
            return f.tag == kWaveFormatAlaw ? AudioCodec::Alaw : AudioCodec::Mulaw;
        return std::nullopt;
    case kWaveFormatImaAdpcm: {
        const uint32_t spb = get_spb(f);
        if (f.bits == 4 && spb >= 9 && (spb - 1) % 8 == 0 && f.block_align == ima_block_align(spb, f.channels))
            return AudioCodec::ImaAdpcm;
        return std::nullopt;
    }
    case kWaveFormatMsAdpcm: {
        // the standard coefficients only (every encoder writes those)
        const uint32_t spb = get_spb(f);
        if (f.bits != 4 || spb < 4 || f.block_align != ms_block_align(spb, f.channels) || f.extra.size() < 4 + 28)
            return std::nullopt;
        if ((f.extra[2] | (f.extra[3] << 8)) != 7)
            return std::nullopt;
        for (int i = 0; i < 7; i++)
            if (get16(&f.extra[4 + 4 * i]) != kMsCoef1[i] || get16(&f.extra[6 + 4 * i]) != kMsCoef2[i])
                return std::nullopt;
        if (f.channels == 1 && spb % 2 != 0)
            return std::nullopt;
        return AudioCodec::MsAdpcm;
    }
    case kWaveFormatAac:
    case kWaveFormatMp3:
    case kWaveFormatOpus: {
        const auto c = f.tag == kWaveFormatAac  ? ext::Codec::Aac
                       : f.tag == kWaveFormatMp3 ? ext::Codec::Mp3
                                                 : ext::Codec::Opus;
        if (f.channels > 2 || !ext::rate_ok(c, f.rate))
            return std::nullopt;
        return f.tag == kWaveFormatAac ? AudioCodec::Aac : f.tag == kWaveFormatMp3 ? AudioCodec::Mp3 : AudioCodec::Opus;
    }
    default: return std::nullopt;
    }
}

uint32_t audio_samples_per_block(const WaveFormat& f)
{
    if (f.tag == kWaveFormatImaAdpcm || f.tag == kWaveFormatMsAdpcm)
        return get_spb(f);
    if (f.tag == kWaveFormatAac || f.tag == kWaveFormatMp3 || f.tag == kWaveFormatOpus)
        return 0;
    return 1;
}

AudioChoice choose_audio_format(const std::vector<WaveFormat>& formats, bool wave2,
                                AudioCodec want, uint32_t rate, uint16_t channels)
{
    int same = -1, other = -1, wanted = -1, any = -1;
    for (size_t i = 0; i < formats.size(); i++) {
        const WaveFormat& f = formats[i];
        if (f.channels != channels)
            continue;
        const auto codec = audio_codec_of(f);
        if (!codec)
            continue;
        const int n = static_cast<int>(i);
        if (*codec == AudioCodec::Pcm) {
            if (f.rate == rate && same < 0)
                same = n;
            else if (f.rate == 44100 && other < 0)
                other = n;
        } else if (f.rate == rate && wave2) {
            if (*codec == want && wanted < 0)
                wanted = n;
            else if (any < 0)
                any = n;
        }
    }
    AudioChoice c;
    c.pcm = same >= 0 ? same : other;
    const int coded = wanted >= 0 ? wanted : any;
    if (want == AudioCodec::Pcm)
        c.pick = c.pcm >= 0 ? c.pcm : coded;
    else
        c.pick = wanted >= 0 ? wanted : c.pcm >= 0 ? c.pcm : any;
    c.coded = c.pick >= 0 && c.pick != c.pcm;
    return c;
}

namespace {

std::optional<ext::Codec> ext_codec(AudioCodec c)
{
    switch (c) {
    case AudioCodec::Aac: return ext::Codec::Aac;
    case AudioCodec::Mp3: return ext::Codec::Mp3;
    case AudioCodec::Opus: return ext::Codec::Opus;
    default: return std::nullopt;
    }
}

}  // namespace

AudioEncoder::AudioEncoder(const WaveFormat& f, uint32_t block_frames)
    : codec_(audio_codec_of(f).value_or(AudioCodec::Pcm)), channels_(f.channels), spb_(audio_samples_per_block(f)),
      block_align_(f.block_align)
{
    if (const auto e = ext_codec(codec_)) {
        const uint32_t bitrate = f.avg_bytes_per_sec ? f.avg_bytes_per_sec * 8 : audio_default_bitrate(codec_);
        ext_ = ext::make_encoder(*e, f.rate, f.channels, bitrate, block_frames);
        spb_ = ext_ ? ext_->frames() : 0;
    }
}

AudioEncoder::~AudioEncoder() = default;

bool AudioEncoder::ok() const
{
    return !ext_codec(codec_) || ext_;
}

uint32_t AudioEncoder::delay_frames() const
{
    return ext_ ? ext_->delay() : 0;
}

bool AudioEncoder::encode(const int16_t* pcm, uint32_t frames, std::vector<uint8_t>* out)
{
    const size_t n = static_cast<size_t>(frames) * channels_;
    switch (codec_) {
    case AudioCodec::Aac:
    case AudioCodec::Mp3:
    case AudioCodec::Opus:
        if (!ext_)
            return false;
        for (uint32_t f = 0; f + spb_ <= frames; f += spb_)
            if (!ext_->encode(pcm + static_cast<size_t>(f) * channels_, out))
                return false;
        break;
    case AudioCodec::Pcm:
        out->reserve(out->size() + n * 2);
        for (size_t i = 0; i < n; i++)
            put16(out, pcm[i]);
        break;
    case AudioCodec::Alaw:
        for (size_t i = 0; i < n; i++)
            out->push_back(alaw_encode(pcm[i]));
        break;
    case AudioCodec::Mulaw:
        for (size_t i = 0; i < n; i++)
            out->push_back(mulaw_encode(pcm[i]));
        break;
    case AudioCodec::ImaAdpcm:
        for (uint32_t f = 0; f + spb_ <= frames; f += spb_)
            encode_ima_block(pcm + static_cast<size_t>(f) * channels_, out);
        break;
    case AudioCodec::MsAdpcm:
        for (uint32_t f = 0; f + spb_ <= frames; f += spb_)
            encode_ms_block(pcm + static_cast<size_t>(f) * channels_, out);
        break;
    }
    return true;
}

void AudioEncoder::encode_ima_block(const int16_t* pcm, std::vector<uint8_t>* out)
{
    const size_t start = out->size();
    ImaState st[8];
    for (int c = 0; c < channels_; c++) {
        // the header holds the first sample exactly
        st[c].pred = pcm[c];
        st[c].index = ima_index_[c];
        put16(out, st[c].pred);
        out->push_back(static_cast<uint8_t>(st[c].index));
        out->push_back(0);
    }
    // then per channel 4 bytes (8 samples, low nibble first), channels in turn
    for (uint32_t f = 1; f < spb_; f += 8)
        for (int c = 0; c < channels_; c++)
            for (int k = 0; k < 8; k += 2) {
                const int lo = ima_compress(&st[c], pcm[(f + k) * channels_ + c]);
                const int hi = ima_compress(&st[c], pcm[(f + k + 1) * channels_ + c]);
                out->push_back(static_cast<uint8_t>(lo | (hi << 4)));
            }
    for (int c = 0; c < channels_; c++)
        ima_index_[c] = st[c].index;
    out->resize(start + block_align_, 0);
}

void AudioEncoder::encode_ms_block(const int16_t* pcm, std::vector<uint8_t>* out)
{
    const size_t start = out->size();
    MsState st[8];
    for (int c = 0; c < channels_; c++) {
        // the predictor with the least error over this block, by trying all
        const int first = pcm[c];
        const int second = pcm[channels_ + c];
        // initial step: a quarter of the first difference, at least 16
        const int delta0 = std::max(16, std::abs(second - first) / 4);
        int64_t best_err = INT64_MAX;
        for (int p = 0; p < 7; p++) {
            MsState t;
            t.pred = p;
            t.delta = delta0;
            t.s2 = first;
            t.s1 = second;
            int64_t err = 0;
            for (uint32_t f = 2; f < spb_; f++) {
                const int x = pcm[f * channels_ + c];
                ms_compress(&t, x);
                err += static_cast<int64_t>(x - t.s1) * (x - t.s1);
            }
            if (err < best_err) {
                best_err = err;
                st[c] = MsState{p, delta0, second, first};
            }
        }
    }
    for (int c = 0; c < channels_; c++)
        out->push_back(static_cast<uint8_t>(st[c].pred));
    for (int c = 0; c < channels_; c++)
        put16(out, st[c].delta);
    for (int c = 0; c < channels_; c++)
        put16(out, st[c].s1);  // iSamp1: the second sample
    for (int c = 0; c < channels_; c++)
        put16(out, st[c].s2);  // iSamp2: the first
    // nibbles in sample order, channels interleaved, high nibble first
    bool high = true;
    uint8_t byte = 0;
    for (uint32_t f = 2; f < spb_; f++)
        for (int c = 0; c < channels_; c++) {
            const int n = ms_compress(&st[c], pcm[f * channels_ + c]);
            if (high) {
                byte = static_cast<uint8_t>(n << 4);
            } else {
                out->push_back(static_cast<uint8_t>(byte | n));
            }
            high = !high;
        }
    if (!high)
        out->push_back(byte);
    out->resize(start + block_align_, 0);
}

bool audio_decode(const WaveFormat& f, const uint8_t* data, size_t size, std::vector<int16_t>* out)
{
    const auto codec = audio_codec_of(f);
    if (!codec)
        return false;
    const int ch = f.channels;
    switch (*codec) {
    case AudioCodec::Pcm:
        for (size_t i = 0; i + 1 < size; i += 2)
            out->push_back(static_cast<int16_t>(get16(data + i)));
        return true;
    case AudioCodec::Alaw:
        for (size_t i = 0; i < size; i++)
            out->push_back(alaw_decode(data[i]));
        return true;
    case AudioCodec::Mulaw:
        for (size_t i = 0; i < size; i++)
            out->push_back(mulaw_decode(data[i]));
        return true;
    case AudioCodec::ImaAdpcm: {
        const uint32_t spb = get_spb(f);
        for (size_t b = 0; b + f.block_align <= size; b += f.block_align) {
            const uint8_t* p = data + b;
            ImaState st[8];
            const size_t base = out->size();
            out->resize(base + static_cast<size_t>(spb) * ch);
            int16_t* o = out->data() + base;
            for (int c = 0; c < ch; c++) {
                st[c].pred = get16(p + 4 * c);
                st[c].index = std::min<int>(p[4 * c + 2], 88);
                o[c] = static_cast<int16_t>(st[c].pred);
            }
            p += 4 * ch;
            for (uint32_t fr = 1; fr < spb; fr += 8)
                for (int c = 0; c < ch; c++)
                    for (int k = 0; k < 8; k += 2) {
                        const uint8_t byte = *p++;
                        o[(fr + k) * ch + c] = static_cast<int16_t>(ima_expand(&st[c], byte & 0x0F));
                        o[(fr + k + 1) * ch + c] = static_cast<int16_t>(ima_expand(&st[c], byte >> 4));
                    }
        }
        return true;
    }
    case AudioCodec::MsAdpcm: {
        const uint32_t spb = get_spb(f);
        for (size_t b = 0; b + f.block_align <= size; b += f.block_align) {
            const uint8_t* p = data + b;
            MsState st[8];
            for (int c = 0; c < ch; c++)
                st[c].pred = std::min<int>(p[c], 6);
            p += ch;
            for (int c = 0; c < ch; c++, p += 2)
                st[c].delta = get16(p);
            for (int c = 0; c < ch; c++, p += 2)
                st[c].s1 = get16(p);
            for (int c = 0; c < ch; c++, p += 2)
                st[c].s2 = get16(p);
            for (int c = 0; c < ch; c++)
                out->push_back(static_cast<int16_t>(st[c].s2));
            for (int c = 0; c < ch; c++)
                out->push_back(static_cast<int16_t>(st[c].s1));
            bool high = true;
            for (uint32_t fr = 2; fr < spb; fr++)
                for (int c = 0; c < ch; c++) {
                    const int n = high ? *p >> 4 : *p++ & 0x0F;
                    high = !high;
                    out->push_back(static_cast<int16_t>(ms_expand(&st[c], n)));
                }
        }
        return true;
    }
    case AudioCodec::Aac:
    case AudioCodec::Mp3:
    case AudioCodec::Opus: return false;  // AudioDecoder
    }
    return false;
}

AudioDecoder::AudioDecoder(const WaveFormat& f) : f_(f)
{
    const auto c = audio_codec_of(f);
    if (!c)
        return;
    if (const auto e = ext_codec(*c)) {
        ext_ = ext::make_decoder(*e, f.rate, f.channels);
        ok_ = ext_ != nullptr;
    } else {
        ok_ = true;
    }
}

AudioDecoder::~AudioDecoder() = default;

uint32_t AudioDecoder::delay_frames() const
{
    return ext_ ? ext_->delay() : 0;
}

bool AudioDecoder::decode(const uint8_t* data, size_t size, std::vector<int16_t>* out)
{
    if (!ok_)
        return false;
    return ext_ ? ext_->decode(data, size, out) : audio_decode(f_, data, size, out);
}

}  // namespace urdp
