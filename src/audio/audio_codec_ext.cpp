// SPDX-License-Identifier: GPL-3.0-or-later
#include "audio/audio_codec_ext.h"

#if URDP_AAC  // built with FDK AAC (URDP_FDK_AAC)
#include <aacdecoder_lib.h>
#include <aacenc_lib.h>
#endif
extern "C" {
#include <layer3.h>  // shine: a C header without extern "C"
}
#include <opus.h>

#include <algorithm>
#include <cstring>
#include <iterator>

#define MINIMP3_IMPLEMENTATION
#define MINIMP3_ONLY_MP3
#include <minimp3.h>

namespace urdp::ext {

namespace {

#if URDP_AAC
constexpr uint32_t kAacRates[] = {96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000};

int aac_rate_index(uint32_t rate)
{
    for (size_t i = 0; i < std::size(kAacRates); i++)
        if (kAacRates[i] == rate)
            return static_cast<int>(i);
    return -1;
}

// ---- AAC-LC ----

class AacEncoder : public Encoder
{
public:
    ~AacEncoder() override
    {
        if (h_)
            aacEncClose(&h_);
    }
    bool open(uint32_t rate, uint16_t channels, uint32_t bitrate)
    {
        channels_ = channels;
        if (aacEncOpen(&h_, 0, channels) != AACENC_OK)
            return false;
        const struct
        {
            AACENC_PARAM p;
            UINT v;
        } params[] = {
            {AACENC_AOT, AOT_AAC_LC},
            {AACENC_SAMPLERATE, rate},
            {AACENC_CHANNELMODE, static_cast<UINT>(channels == 1 ? MODE_1 : MODE_2)},
            {AACENC_CHANNELORDER, 1},  // WAV order
            {AACENC_BITRATE, bitrate},
            {AACENC_TRANSMUX, TT_MP4_RAW},
            {AACENC_AFTERBURNER, 1},
        };
        for (const auto& p : params)
            if (aacEncoder_SetParam(h_, p.p, p.v) != AACENC_OK)
                return false;
        if (aacEncEncode(h_, nullptr, nullptr, nullptr, nullptr) != AACENC_OK)
            return false;
        AACENC_InfoStruct info{};
        if (aacEncInfo(h_, &info) != AACENC_OK)
            return false;
        frames_ = info.frameLength;
        delay_ = info.nDelay;
        out_.resize(std::max<UINT>(info.maxOutBufBytes, 768u * channels));
        return frames_ > 0;
    }
    bool encode(const int16_t* pcm, std::vector<uint8_t>* out) override
    {
        void* in_bufs[] = {const_cast<int16_t*>(pcm)};
        INT in_ids[] = {IN_AUDIO_DATA};
        INT in_sizes[] = {static_cast<INT>(frames_ * channels_ * sizeof(int16_t))};
        INT in_el[] = {sizeof(int16_t)};
        AACENC_BufDesc in{1, in_bufs, in_ids, in_sizes, in_el};
        void* out_bufs[] = {out_.data()};
        INT out_ids[] = {OUT_BITSTREAM_DATA};
        INT out_sizes[] = {static_cast<INT>(out_.size())};
        INT out_el[] = {1};
        AACENC_BufDesc ob{1, out_bufs, out_ids, out_sizes, out_el};
        AACENC_InArgs ia{};
        ia.numInSamples = static_cast<INT>(frames_ * channels_);
        AACENC_OutArgs oa{};
        if (aacEncEncode(h_, &in, &ob, &ia, &oa) != AACENC_OK)
            return false;
        out->insert(out->end(), out_.begin(), out_.begin() + oa.numOutBytes);
        return true;
    }

private:
    HANDLE_AACENCODER h_ = nullptr;
    uint16_t channels_ = 0;
    std::vector<uint8_t> out_;
};

class AacDecoder : public Decoder
{
public:
    ~AacDecoder() override
    {
        if (h_)
            aacDecoder_Close(h_);
    }
    bool open(uint32_t rate, uint16_t channels)
    {
        const int sfi = aac_rate_index(rate);
        if (sfi < 0 || channels < 1 || channels > 2)
            return false;
        h_ = aacDecoder_Open(TT_MP4_RAW, 1);
        if (!h_)
            return false;
        // its output limiter looks 1744 frames (36 ms) ahead: delay for
        // nothing, the encoder's input was 16-bit PCM that did not clip
        if (aacDecoder_SetParam(h_, AAC_PCM_LIMITER_ENABLE, 0) != AAC_DEC_OK)
            return false;
        // AudioSpecificConfig: AAC-LC, the rate's index, the channels
        UCHAR asc[2] = {static_cast<UCHAR>((AOT_AAC_LC << 3) | (sfi >> 1)),
                        static_cast<UCHAR>(((sfi & 1) << 7) | (channels << 3))};
        UCHAR* conf[] = {asc};
        UINT conf_size[] = {2};
        channels_ = channels;
        pcm_.resize(2048u * 8);
        return aacDecoder_ConfigRaw(h_, conf, conf_size) == AAC_DEC_OK;
    }
    bool decode(const uint8_t* data, size_t size, std::vector<int16_t>* out) override
    {
        UCHAR* in[] = {const_cast<UCHAR*>(data)};
        const UINT in_size[] = {static_cast<UINT>(size)};
        UINT left = in_size[0];
        if (aacDecoder_Fill(h_, in, in_size, &left) != AAC_DEC_OK)
            return false;
        for (;;) {
            const AAC_DECODER_ERROR e =
                aacDecoder_DecodeFrame(h_, pcm_.data(), static_cast<INT>(pcm_.size()), 0);
            if (e == AAC_DEC_NOT_ENOUGH_BITS)
                return true;
            if (e != AAC_DEC_OK)
                return false;
            const CStreamInfo* info = aacDecoder_GetStreamInfo(h_);
            if (!info || info->numChannels != channels_)
                return false;
            delay_ = info->outputDelay;  // 1024 for AAC-LC (the MDCT overlap)
            out->insert(out->end(), pcm_.begin(), pcm_.begin() + info->frameSize * info->numChannels);
        }
    }

private:
    HANDLE_AACDECODER h_ = nullptr;
    int channels_ = 0;
    std::vector<INT_PCM> pcm_;
};

#endif  // URDP_AAC

// ---- MP3 ----

// Measured (test_audio_codec checks the sum): shine's analysis filter bank
// and MDCT, and the 529 frames of every layer III decoder's synthesis
constexpr uint32_t kShineDelay = 528;
constexpr uint32_t kMp3DecoderDelay = 529;

class Mp3Encoder : public Encoder
{
public:
    ~Mp3Encoder() override
    {
        if (s_)
            shine_close(s_);
    }
    bool open(uint32_t rate, uint16_t channels, uint32_t bitrate)
    {
        shine_config_t cfg{};
        shine_set_config_mpeg_defaults(&cfg.mpeg);
        cfg.wave.channels = channels == 1 ? PCM_MONO : PCM_STEREO;
        cfg.wave.samplerate = static_cast<int>(rate);
        cfg.mpeg.mode = channels == 1 ? MONO : STEREO;
        // the nearest bitrate MPEG-1 layer III has
        static const int kRates[] = {32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320};
        const int want = static_cast<int>(bitrate / 1000);
        int best = kRates[0];
        for (const int r : kRates)
            if (std::abs(r - want) < std::abs(best - want))
                best = r;
        cfg.mpeg.bitr = best;
        if (shine_check_config(cfg.wave.samplerate, cfg.mpeg.bitr) != MPEG_I)  // MPEG-1 only
            return false;
        s_ = shine_initialise(&cfg);
        if (!s_)
            return false;
        channels_ = channels;
        frames_ = static_cast<uint32_t>(shine_samples_per_pass(s_));
        delay_ = kShineDelay;
        buf_.resize(static_cast<size_t>(frames_) * channels);
        return true;
    }
    bool encode(const int16_t* pcm, std::vector<uint8_t>* out) override
    {
        std::copy_n(pcm, buf_.size(), buf_.begin());  // shine's input is not const
        int written = 0;
        const unsigned char* p = shine_encode_buffer_interleaved(s_, buf_.data(), &written);
        if (!p || written < 0)
            return false;
        out->insert(out->end(), p, p + written);
        return true;
    }

private:
    shine_t s_ = nullptr;
    uint16_t channels_ = 0;
    std::vector<int16_t> buf_;
};

class Mp3Decoder : public Decoder
{
public:
    explicit Mp3Decoder(uint16_t channels) : channels_(channels)
    {
        mp3dec_init(&dec_);
        delay_ = kMp3DecoderDelay;
    }
    bool decode(const uint8_t* data, size_t size, std::vector<int16_t>* out) override
    {
        // whole frames, one or more
        size_t at = 0;
        while (at < size) {
            mp3dec_frame_info_t info{};
            int n = mp3dec_decode_frame(&dec_, data + at, static_cast<int>(size - at), pcm_, &info);
            if (info.frame_bytes == 0 && !synced_) {
                // minimp3 takes the first header of a stream only with the
                // next frame's after it; the first packet alone would wait
                // a packet (and shift the time of the rest): show it the
                // frame twice, keep the first
                twice_.assign(data + at, data + size);
                twice_.insert(twice_.end(), data + at, data + size);
                n = mp3dec_decode_frame(&dec_, twice_.data(), static_cast<int>(twice_.size()), pcm_, &info);
                if (info.frame_bytes > static_cast<int>(size - at))
                    return false;
            }
            if (info.frame_bytes == 0)
                return at > 0;  // no frame in the rest
            synced_ = true;
            at += static_cast<size_t>(info.frame_bytes);
            if (n > 0) {
                if (info.channels != channels_)
                    return false;
                out->insert(out->end(), pcm_, pcm_ + static_cast<size_t>(n) * info.channels);
            }
        }
        return true;
    }

private:
    mp3dec_t dec_{};
    uint16_t channels_;
    bool synced_ = false;
    std::vector<uint8_t> twice_;
    int16_t pcm_[MINIMP3_MAX_SAMPLES_PER_FRAME];
};

// ---- Opus ----

class OpusEncoderImpl : public Encoder
{
public:
    ~OpusEncoderImpl() override
    {
        if (e_)
            opus_encoder_destroy(e_);
    }
    bool open(uint32_t rate, uint16_t channels, uint32_t bitrate, uint32_t block_frames)
    {
        int err = 0;
        // CELT only: the least delay (2.5 ms look-ahead), for any sound
        e_ = opus_encoder_create(static_cast<opus_int32>(rate), channels, OPUS_APPLICATION_RESTRICTED_LOWDELAY,
                                 &err);
        if (err != OPUS_OK || !e_)
            return false;
        if (opus_encoder_ctl(e_, OPUS_SET_BITRATE(static_cast<opus_int32>(bitrate))) != OPUS_OK)
            return false;
        opus_int32 look = 0;
        opus_encoder_ctl(e_, OPUS_GET_LOOKAHEAD(&look));
        delay_ = static_cast<uint32_t>(look);
        // 2.5, 5, 10, 20, 40, 60 ms: the largest up to block_frames
        const uint32_t unit = rate / 400;
        frames_ = unit;
        for (const uint32_t m : {2u, 4u, 8u, 16u, 24u})
            if (unit * m <= block_frames)
                frames_ = unit * m;
        channels_ = channels;
        return true;
    }
    bool encode(const int16_t* pcm, std::vector<uint8_t>* out) override
    {
        uint8_t buf[4000];
        const opus_int32 n = opus_encode(e_, pcm, static_cast<int>(frames_), buf, sizeof buf);
        if (n < 0)
            return false;
        out->insert(out->end(), buf, buf + n);
        return true;
    }

private:
    OpusEncoder* e_ = nullptr;
    uint16_t channels_ = 0;
};

class OpusDecoderImpl : public Decoder
{
public:
    ~OpusDecoderImpl() override
    {
        if (d_)
            opus_decoder_destroy(d_);
    }
    bool open(uint32_t rate, uint16_t channels)
    {
        int err = 0;
        d_ = opus_decoder_create(static_cast<opus_int32>(rate), channels, &err);
        channels_ = channels;
        pcm_.resize(5760u * channels);  // 120 ms at 48 kHz, the longest packet
        return err == OPUS_OK && d_;
    }
    bool decode(const uint8_t* data, size_t size, std::vector<int16_t>* out) override
    {
        const int n = opus_decode(d_, data, static_cast<opus_int32>(size), pcm_.data(), 5760, 0);
        if (n < 0)
            return false;
        out->insert(out->end(), pcm_.begin(), pcm_.begin() + static_cast<size_t>(n) * channels_);
        return true;
    }

private:
    OpusDecoder* d_ = nullptr;
    uint16_t channels_ = 0;
    std::vector<int16_t> pcm_;
};

}  // namespace

bool rate_ok(Codec c, uint32_t rate)
{
    switch (c) {
    case Codec::Aac:
#if URDP_AAC
        return aac_rate_index(rate) >= 0;
#else
        return false;  // built without FDK AAC
#endif

    case Codec::Mp3: return rate == 32000 || rate == 44100 || rate == 48000;
    case Codec::Opus: return rate == 8000 || rate == 12000 || rate == 16000 || rate == 24000 || rate == 48000;
    }
    return false;
}

std::unique_ptr<Encoder> make_encoder(Codec c, uint32_t rate, uint16_t channels, uint32_t bitrate,
                                      uint32_t block_frames)
{
    if (channels < 1 || channels > 2 || !rate_ok(c, rate))
        return nullptr;
    switch (c) {
#if URDP_AAC
    case Codec::Aac: {
        auto e = std::make_unique<AacEncoder>();
        return e->open(rate, channels, bitrate) ? std::move(e) : nullptr;
    }
#else
    case Codec::Aac: return nullptr;
#endif
    case Codec::Mp3: {
        auto e = std::make_unique<Mp3Encoder>();
        return e->open(rate, channels, bitrate) ? std::move(e) : nullptr;
    }
    case Codec::Opus: {
        auto e = std::make_unique<OpusEncoderImpl>();
        return e->open(rate, channels, bitrate, block_frames) ? std::move(e) : nullptr;
    }
    }
    return nullptr;
}

std::unique_ptr<Decoder> make_decoder(Codec c, uint32_t rate, uint16_t channels)
{
    if (channels < 1 || channels > 2 || !rate_ok(c, rate))
        return nullptr;
    switch (c) {
#if URDP_AAC
    case Codec::Aac: {
        auto d = std::make_unique<AacDecoder>();
        return d->open(rate, channels) ? std::move(d) : nullptr;
    }
#else
    case Codec::Aac: return nullptr;
#endif
    case Codec::Mp3: return std::make_unique<Mp3Decoder>(channels);
    case Codec::Opus: {
        auto d = std::make_unique<OpusDecoderImpl>();
        return d->open(rate, channels) ? std::move(d) : nullptr;
    }
    }
    return nullptr;
}

}  // namespace urdp::ext
