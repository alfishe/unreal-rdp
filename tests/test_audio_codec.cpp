// SPDX-License-Identifier: GPL-3.0-or-later
#include "audio/audio_codec.h"

#include <algorithm>
#include <cmath>
#include <string>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "check.h"

namespace {
// the library codecs this build has (AAC only with URDP_FDK_AAC)
constexpr urdp::AudioCodec kLibraryCodecs[] = {
#if URDP_AAC
    urdp::AudioCodec::Aac,
#endif
    urdp::AudioCodec::Mp3, urdp::AudioCodec::Opus};
}  // namespace

using namespace urdp;

namespace {

// A deterministic stereo test signal that covers what codecs get wrong:
// tones, a sweep, noise, silence, full scale and clipping, a step.
std::vector<int16_t> test_signal(uint32_t frames)
{
    std::vector<int16_t> s(static_cast<size_t>(frames) * 2);
    uint32_t rnd = 1;
    for (uint32_t i = 0; i < frames; i++) {
        const double t = i / 48000.0;
        double l = 0, r = 0;
        const uint32_t part = i * 8 / frames;
        switch (part) {
        case 0: l = 0.5 * std::sin(2 * M_PI * 440 * t); r = 0.3 * std::sin(2 * M_PI * 1000 * t); break;
        case 1: l = r = 0.7 * std::sin(2 * M_PI * (200 + 8000 * t) * t); break;
        case 2:
            rnd = rnd * 1103515245 + 12345;
            l = ((rnd >> 8) % 20001 - 10000) / 32768.0;
            r = -l;
            break;
        case 3: l = r = 0; break;
        case 4: l = 1.2 * std::sin(2 * M_PI * 100 * t); r = -1.2 * std::sin(2 * M_PI * 150 * t); break;
        case 5: l = (i / 50) % 2 ? 0.9 : -0.9; r = 0.001 * std::sin(2 * M_PI * 3000 * t); break;
        case 6: l = 0.05 * std::sin(2 * M_PI * 5000 * t); r = 0.99 * std::sin(2 * M_PI * 60 * t); break;
        default: l = r = 0.25 * std::sin(2 * M_PI * 15000 * t); break;
        }
        s[2 * i] = static_cast<int16_t>(std::clamp(l, -1.0, 1.0) * 32767);
        s[2 * i + 1] = static_cast<int16_t>(std::clamp(r, -1.0, 1.0) * 32767);
    }
    return s;
}

uint64_t fnv(const int16_t* p, size_t n)
{
    uint64_t h = 1469598103934665603ULL;
    const auto* b = reinterpret_cast<const uint8_t*>(p);
    for (size_t i = 0; i < n * 2; i++) {
        h ^= b[i];
        h *= 1099511628211ULL;
    }
    return h;
}

// signal to noise ratio of b against a, dB
double snr(const std::vector<int16_t>& a, const std::vector<int16_t>& b, size_t from, size_t to)
{
    double sig = 0, err = 0;
    for (size_t i = from; i < to && i < a.size() && i < b.size(); i++) {
        sig += static_cast<double>(a[i]) * a[i];
        err += (static_cast<double>(a[i]) - b[i]) * (static_cast<double>(a[i]) - b[i]);
    }
    return err == 0 ? 200 : 10 * std::log10(sig / err);
}

// frames of the test signal per codec: whole blocks
constexpr uint32_t kFrames = 481 * 20;  // IMA blocks of 481
constexpr uint32_t kMsFrames = 480 * 20;

// IMA ADPCM as ffmpeg decodes it: the step multiplied out,
// ((2 * n + 1) * step) >> 3, where the IMA reference (and Microsoft's ACM
// codec, which Windows clients use) adds shifted steps. Only to check the
// layout of our blocks against ffmpeg exactly.
std::vector<int16_t> ima_decode_like_ffmpeg(const WaveFormat& f, const std::vector<uint8_t>& bits)
{
    static const int steps[89] = {
        7,     8,     9,     10,    11,    12,    13,    14,    16,    17,    19,    21,    23,    25,    28,
        31,    34,    37,    41,    45,    50,    55,    60,    66,    73,    80,    88,    97,    107,   118,
        130,   143,   157,   173,   190,   209,   230,   253,   279,   307,   337,   371,   408,   449,   494,
        544,   598,   658,   724,   796,   876,   963,   1060,  1166,  1282,  1411,  1552,  1707,  1878,  2066,
        2272,  2499,  2749,  3024,  3327,  3660,  4026,  4428,  4871,  5358,  5894,  6484,  7132,  7845,  8630,
        9493,  10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767};
    static const int index_step[8] = {-1, -1, -1, -1, 2, 4, 6, 8};
    const int ch = f.channels;
    const uint32_t spb = audio_samples_per_block(f);
    std::vector<int16_t> out;
    for (size_t b = 0; b + f.block_align <= bits.size(); b += f.block_align) {
        const uint8_t* p = bits.data() + b;
        int pred[8], idx[8];
        const size_t base = out.size();
        out.resize(base + static_cast<size_t>(spb) * ch);
        for (int c = 0; c < ch; c++) {
            pred[c] = static_cast<int16_t>(p[4 * c] | (p[4 * c + 1] << 8));
            idx[c] = p[4 * c + 2];
            out[base + c] = static_cast<int16_t>(pred[c]);
        }
        p += 4 * ch;
        for (uint32_t fr = 1; fr < spb; fr += 8)
            for (int c = 0; c < ch; c++)
                for (int k = 0; k < 8; k++) {
                    const int n = k % 2 ? *p++ >> 4 : *p & 0x0F;
                    const int diff = ((2 * (n & 7) + 1) * steps[idx[c]]) >> 3;
                    pred[c] = std::clamp(n & 8 ? pred[c] - diff : pred[c] + diff, -32768, 32767);
                    idx[c] = std::clamp(idx[c] + index_step[n & 7], 0, 88);
                    out[base + (fr + k) * ch + c] = static_cast<int16_t>(pred[c]);
                }
    }
    return out;
}

struct Case
{
    AudioCodec codec;
    uint32_t frames;
    double min_snr_tone;   // on the 440/1000 Hz tones
    uint64_t ffmpeg_hash;  // ffmpeg's decoding of our stream (below)
};

}  // namespace

static void test_g711_known_values()
{
    // ITU-T G.711 reference values
    CHECK_EQ(mulaw_encode(0), 0xFF);
    CHECK_EQ(mulaw_encode(-1), 0x7F);
    CHECK_EQ(mulaw_encode(32767), 0x80);
    CHECK_EQ(mulaw_encode(-32768), 0x00);
    CHECK_EQ(mulaw_decode(0xFF), 0);
    CHECK_EQ(mulaw_decode(0x80), 32124);
    CHECK_EQ(mulaw_decode(0x00), -32124);
    CHECK_EQ(alaw_encode(0), 0xD5);
    CHECK_EQ(alaw_encode(-1), 0x55);
    CHECK_EQ(alaw_encode(32767), 0xAA);
    CHECK_EQ(alaw_encode(-32768), 0x2A);
    CHECK_EQ(alaw_decode(0xD5), 8);
    CHECK_EQ(alaw_decode(0xAA), 32256);
    CHECK_EQ(alaw_decode(0x2A), -32256);
    // every code decodes and encodes back to itself (mu-law: but for the
    // two zeros)
    for (int c = 0; c < 256; c++) {
        CHECK_EQ(alaw_encode(alaw_decode(static_cast<uint8_t>(c))), c);
        if (c != 0x7F)
            CHECK_EQ(mulaw_encode(mulaw_decode(static_cast<uint8_t>(c))), c);
    }
}

static void test_formats()
{
    WaveFormat f = audio_wave_format(AudioCodec::ImaAdpcm, 48000, 2, 480);
    CHECK_EQ(f.tag, kWaveFormatImaAdpcm);
    CHECK_EQ(audio_samples_per_block(f), 481u);
    CHECK_EQ(f.block_align, 8 + 60 * 8);
    CHECK(audio_codec_of(f) == AudioCodec::ImaAdpcm);
    f = audio_wave_format(AudioCodec::MsAdpcm, 48000, 2, 480);
    CHECK_EQ(audio_samples_per_block(f), 480u);
    CHECK_EQ(f.block_align, 14 + 478);
    CHECK_EQ(f.extra.size(), 32u);
    CHECK(audio_codec_of(f) == AudioCodec::MsAdpcm);
    f = audio_wave_format(AudioCodec::MsAdpcm, 22050, 1, 220);
    CHECK_EQ(f.block_align, 7 + 109);
    CHECK(audio_codec_of(f) == AudioCodec::MsAdpcm);
    f = audio_wave_format(AudioCodec::Alaw, 48000, 2, 480);
    CHECK(f.block_align == 2 && f.bits == 8 && f.avg_bytes_per_sec == 96000);
    f = audio_wave_format(AudioCodec::Pcm, 44100, 2, 441);
    CHECK(f.block_align == 4 && f.avg_bytes_per_sec == 176400);
    // formats not to encode
    WaveFormat bad = audio_wave_format(AudioCodec::ImaAdpcm, 48000, 2, 480);
    bad.block_align++;
    CHECK(!audio_codec_of(bad));
    bad = audio_wave_format(AudioCodec::MsAdpcm, 48000, 2, 480);
    bad.extra[4] = 1;  // other coefficients
    CHECK(!audio_codec_of(bad));
    bad = audio_wave_format(AudioCodec::Pcm, 48000, 2, 480);
    bad.bits = 8;
    CHECK(!audio_codec_of(bad));
    bad.tag = 0x0161;  // WMA
    CHECK(!audio_codec_of(bad));
    for (AudioCodec c : kAllAudioCodecs)
        CHECK(audio_codec_by_name(audio_codec_name(c)) == c);
    CHECK(!audio_codec_by_name("wma"));
    // the library codecs: FreeRDP's description, at rates they take
    for (AudioCodec c : kLibraryCodecs) {
        f = audio_wave_format(c, 48000, 2, 480);
        CHECK(audio_codec_of(f) == c && f.extra.empty() && f.bits == 16 && f.block_align == 4);
        CHECK_EQ(f.avg_bytes_per_sec, audio_default_bitrate(c) / 8);
        CHECK_EQ(audio_wave_format(c, 48000, 2, 480, 64000).avg_bytes_per_sec, 8000u);
        CHECK_EQ(audio_samples_per_block(f), 0u);
        f.rate = 44000;
        CHECK(!audio_codec_of(f));
        f.rate = 48000;
        f.channels = 3;
        CHECK(!audio_codec_of(f));
    }
    f = audio_wave_format(AudioCodec::Opus, 44100, 2, 441);
    CHECK(!audio_codec_of(f));  // Opus: 8, 12, 16, 24, 48 kHz
}

static void test_round_trips()
{
    // ffmpeg_hash: FNV-1a of what ffmpeg 6.1 decodes from our stream, made
    // with URDP_DUMP_CODEC_DIR=DIR test_audio_codec, then for each DIR/X.wav
    // "ffmpeg -i X.wav -f s16le X.raw" and FNV-1a 64 over the bytes. An
    // independent decoder agreeing exactly checks the block layout, header
    // fields and the prediction of the encoder, not just our own round trip.
    const Case cases[] = {
        {AudioCodec::Pcm, kFrames, 200, 0x5dcef74eff4d1d18ULL},
        {AudioCodec::Alaw, kFrames, 35, 0xfea55b98f6c6e4cbULL},
        {AudioCodec::Mulaw, kFrames, 33, 0x68287f6e51b112b6ULL},
        {AudioCodec::ImaAdpcm, kFrames, 27, 0x132efe9f9f8b4527ULL},
        {AudioCodec::MsAdpcm, kMsFrames, 40, 0x66ba56ac5c010773ULL},
    };
    for (const Case& c : cases) {
        const auto pcm = test_signal(c.frames);
        const WaveFormat f = audio_wave_format(c.codec, 48000, 2, 480);
        AudioEncoder enc(f);
        std::vector<uint8_t> bits;
        enc.encode(pcm.data(), c.frames, &bits);
        const uint32_t spb = audio_samples_per_block(f);
        CHECK_EQ(bits.size(), static_cast<size_t>(c.frames / spb) * f.block_align);
        std::vector<int16_t> back;
        CHECK(audio_decode(f, bits.data(), bits.size(), &back));
        CHECK_EQ(back.size(), pcm.size());
        const double s = snr(pcm, back, 0, pcm.size() / 8);
        std::printf("%-10s %5zu bytes, tones %.1f dB, all %.1f dB, decoded %016llx\n", audio_codec_name(c.codec),
                    bits.size(), s, snr(pcm, back, 0, pcm.size()),
                    static_cast<unsigned long long>(fnv(back.data(), back.size())));
        CHECK(s >= c.min_snr_tone);
        if (getenv("URDP_DUMP_CODEC_DIR")) {
            // for tests/data/README: the stream as a WAV file for ffmpeg
            char path[512];
            std::snprintf(path, sizeof path, "%s/%s.wav", getenv("URDP_DUMP_CODEC_DIR"), audio_codec_name(c.codec));
            FILE* fp = std::fopen(path, "wb");
            CHECK(fp != nullptr);
            if (!fp)
                continue;
            std::vector<uint8_t> h;
            auto u32 = [&](uint32_t v) { for (int i = 0; i < 4; i++) h.push_back(static_cast<uint8_t>(v >> (8 * i))); };
            auto u16 = [&](uint32_t v) { for (int i = 0; i < 2; i++) h.push_back(static_cast<uint8_t>(v >> (8 * i))); };
            const uint32_t fmt_len = 16 + (f.extra.empty() && f.tag == kWaveFormatPcm ? 0 : 2 + static_cast<uint32_t>(f.extra.size()));
            h.insert(h.end(), {'R', 'I', 'F', 'F'});
            u32(4 + 8 + fmt_len + 8 + static_cast<uint32_t>(bits.size()));
            h.insert(h.end(), {'W', 'A', 'V', 'E', 'f', 'm', 't', ' '});
            u32(fmt_len);
            u16(f.tag);
            u16(f.channels);
            u32(f.rate);
            u32(f.avg_bytes_per_sec);
            u16(f.block_align);
            u16(f.bits);
            if (fmt_len > 16) {
                u16(static_cast<uint32_t>(f.extra.size()));
                h.insert(h.end(), f.extra.begin(), f.extra.end());
            }
            h.insert(h.end(), {'d', 'a', 't', 'a'});
            u32(static_cast<uint32_t>(bits.size()));
            std::fwrite(h.data(), 1, h.size(), fp);
            std::fwrite(bits.data(), 1, bits.size(), fp);
            std::fclose(fp);
        }
        if (c.codec == AudioCodec::ImaAdpcm) {
            const auto ff = ima_decode_like_ffmpeg(f, bits);
            CHECK_EQ(fnv(ff.data(), ff.size()), c.ffmpeg_hash);
            CHECK(snr(back, ff, 0, back.size()) > 40);  // the two ways differ by little
        } else {
            CHECK_EQ(fnv(back.data(), back.size()), c.ffmpeg_hash);
        }
    }
}

static void test_ima_index_carries_over()
{
    // a loud block, then a quiet one: the second starts from the first's
    // step index (no full scale overshoot at the start of each block)
    const WaveFormat f = audio_wave_format(AudioCodec::ImaAdpcm, 48000, 1, 480);
    AudioEncoder enc(f);
    std::vector<int16_t> pcm(481 * 2);
    for (size_t i = 0; i < 481; i++)
        pcm[i] = static_cast<int16_t>(i % 2 ? 30000 : -30000);
    std::vector<uint8_t> bits;
    enc.encode(pcm.data(), 962, &bits);
    CHECK_EQ(bits.size(), 2u * f.block_align);
    CHECK(bits[f.block_align + 2] > 40);  // the step index of the second block
}

// A sweep (unique alignment) and the two tones, at half scale
std::vector<int16_t> lib_signal(uint32_t frames)
{
    std::vector<int16_t> s(static_cast<size_t>(frames) * 2);
    double ph = 0;
    for (uint32_t i = 0; i < frames; i++) {
        const double t = i / 48000.0;
        double l, r;
        if (i < 48000) {  // 1 s: 200 Hz to 4 kHz
            ph += 2 * M_PI * (200 + 3800 * t);
            l = r = 0.5 * std::sin(ph / 48000.0 * 1.0);
        } else {
            l = 0.5 * std::sin(2 * M_PI * 440 * t);
            r = 0.5 * std::sin(2 * M_PI * 1000 * t);
        }
        s[2 * i] = static_cast<int16_t>(l * 32767);
        s[2 * i + 1] = static_cast<int16_t>(r * 32767);
    }
    return s;
}

static void test_library_codecs()
{
    const struct
    {
        AudioCodec codec;
        uint32_t spb;
        uint32_t enc_delay, dec_delay;  // frames, as measured once
        double min_snr;                 // dB, on the tones
    } cases[] = {
#if URDP_AAC
        {AudioCodec::Aac, 1024, 2048, 1024, 50},
#endif
        {AudioCodec::Mp3, 1152, 528, 529, 60},
        {AudioCodec::Opus, 480, 120, 0, 35},
    };
    constexpr uint32_t kFramesLib = 48000 * 3;
    for (const auto& c : cases) {
        const WaveFormat f = audio_wave_format(c.codec, 48000, 2, 480);
        AudioEncoder enc(f, 480);
        AudioDecoder dec(f);
        CHECK(enc.ok() && dec.ok());
        if (!enc.ok() || !dec.ok())
            continue;
        CHECK_EQ(enc.samples_per_block(), c.spb);
        CHECK_EQ(enc.delay_frames(), c.enc_delay);
        const auto pcm = lib_signal(kFramesLib);
        // as the client hears it: the packet of the block starting at frame
        // k * spb, stamped k * spb - the encoder's delay, played from that
        // less the decoder's: then the sound is where it was (lag 0) only
        // if both report their real delay
        std::vector<int16_t> heard(pcm.size(), 0);
        size_t bytes = 0, packets = 0, empty = 0;
        // URDP_DUMP_CODEC_DIR: the packets as "u32le length, bytes" for the
        // client's tests (tests/data/audio/urdp_*.pkts there), and the hash
        // of all they decode to, here
        std::vector<uint8_t> dump;
        std::vector<int16_t> all;
        for (uint32_t k = 0; (k + 1) * c.spb <= kFramesLib; k++) {
            std::vector<uint8_t> pkt;
            CHECK(enc.encode(pcm.data() + static_cast<size_t>(k) * c.spb * 2, c.spb, &pkt));
            bytes += pkt.size();
            packets++;
            if (pkt.empty()) {
                empty++;
                continue;
            }
            for (int i = 0; i < 4; i++)
                dump.push_back(static_cast<uint8_t>(pkt.size() >> (8 * i)));
            dump.insert(dump.end(), pkt.begin(), pkt.end());
            std::vector<int16_t> out;
            CHECK(dec.decode(pkt.data(), pkt.size(), &out));
            all.insert(all.end(), out.begin(), out.end());
            const int64_t at = static_cast<int64_t>(k) * c.spb - enc.delay_frames() - dec.delay_frames();
            for (size_t i = 0; i < out.size(); i++) {
                const int64_t pos = at * 2 + static_cast<int64_t>(i);
                if (pos >= 0 && pos < static_cast<int64_t>(heard.size()))
                    heard[static_cast<size_t>(pos)] = out[i];
            }
        }
        // alignment on the sweep (0.2..0.9 s): the lag with the most
        // correlation, within +- 4000 frames
        int best_lag = 0;
        double best = -1e300;
        for (int lag = -4000; lag <= 4000; lag++) {
            double s = 0;
            for (uint32_t i = 9600; i < 43200; i += 3)
                s += static_cast<double>(pcm[2 * i]) * heard[2 * (i + lag)];
            if (s > best) {
                best = s;
                best_lag = lag;
            }
        }
        // the tones after the sweep, 1.2..2.8 s
        std::vector<int16_t> a(pcm.begin() + 2 * 57600, pcm.begin() + 2 * 134400);
        std::vector<int16_t> b(heard.begin() + 2 * 57600, heard.begin() + 2 * 134400);
        const double q = snr(a, b, 0, a.size());
        const double kbit = bytes * 8.0 / (packets * c.spb / 48000.0) / 1000;
        CHECK_EQ(dec.delay_frames(), c.dec_delay);
        std::printf("%-5s decoded %zu frames, hash %016llx\n", audio_codec_name(c.codec), all.size() / 2,
                    static_cast<unsigned long long>(fnv(all.data(), all.size())));
        if (getenv("URDP_DUMP_CODEC_DIR")) {
            const std::string path =
                std::string(getenv("URDP_DUMP_CODEC_DIR")) + "/urdp_" + audio_codec_name(c.codec) + ".pkts";
            FILE* fp = std::fopen(path.c_str(), "wb");
            CHECK(fp != nullptr);
            if (fp) {
                std::fwrite(dump.data(), 1, dump.size(), fp);
                std::fclose(fp);
            }
        }
        std::printf("%-5s %u frames/packet, delay %u + %u frames (%.1f ms), lag %d, %.0f kbit/s (%zu empty), "
                    "tones %.1f dB\n",
                    audio_codec_name(c.codec), enc.samples_per_block(), enc.delay_frames(), dec.delay_frames(),
                    (enc.delay_frames() + dec.delay_frames()) / 48.0, best_lag, kbit, empty, q);
        CHECK(best_lag >= -1 && best_lag <= 1);  // the timestamps put the sound where it was
        CHECK(q > c.min_snr);
        const double want = audio_default_bitrate(c.codec) / 1000.0;
        CHECK(kbit > want * 0.75 && kbit < want * 1.25);
        CHECK(empty <= 2);
    }
    // Opus takes its frame size from the block length: 2.5 to 60 ms
    for (const auto& [want, got] : {std::pair{100u, 120u}, {480u, 480u}, {960u, 960u}, {1000u, 960u}, {5000u, 2880u}}) {
        AudioEncoder e(audio_wave_format(AudioCodec::Opus, 48000, 2, want), want);
        CHECK_EQ(e.samples_per_block(), got);
    }
    // a bitrate from the format
    {
        const WaveFormat f = audio_wave_format(AudioCodec::Opus, 48000, 2, 480, 32000);
        AudioEncoder e(f, 480);
        const auto pcm = lib_signal(48000);
        std::vector<uint8_t> out;
        CHECK(e.encode(pcm.data(), 48000, &out));
        CHECK(out.size() * 8 < 32000 * 1.3);
    }
}

// garbage into the decoders: refused or decoded, never a crash (ASan)
// One tone through codec c at its default bitrate, both channels; the
// decoded sound aligned by the reported delays. Fits the tone (known
// frequency) over 0.25..0.75 s: gain = fitted amplitude / played, thd_n =
// what is left over relative to the tone.
struct ToneResult
{
    double gain_db, thd_n_db;
};

// in (stereo, 48 kHz) through codec c and back, placed by the reported
// delays
std::vector<int16_t> through(AudioCodec c, const std::vector<int16_t>& in)
{
    const WaveFormat f = audio_wave_format(c, 48000, 2, 480);
    AudioEncoder enc(f, 480);
    AudioDecoder dec(f);
    const uint32_t spb = enc.samples_per_block(), n = static_cast<uint32_t>(in.size() / 2);
    std::vector<int16_t> heard(in.size(), 0);
    for (uint32_t k = 0; (k + 1) * spb <= n; k++) {
        std::vector<uint8_t> pkt;
        std::vector<int16_t> out;
        CHECK(enc.encode(in.data() + static_cast<size_t>(k) * spb * 2, spb, &pkt));
        CHECK(dec.decode(pkt.data(), pkt.size(), &out));
        const int64_t start = static_cast<int64_t>(k) * spb - enc.delay_frames() - dec.delay_frames();
        for (size_t i = 0; i < out.size(); i++) {
            const int64_t pos = start * 2 + static_cast<int64_t>(i);
            if (pos >= 0 && pos < static_cast<int64_t>(heard.size()))
                heard[static_cast<size_t>(pos)] = out[i];
        }
    }
    return heard;
}

ToneResult tone_through(AudioCodec c, double freq, double amp)
{
    std::vector<int16_t> in(48000 * 2);
    for (uint32_t i = 0; i < 48000; i++)
        in[2 * i] = in[2 * i + 1] = static_cast<int16_t>(std::lround(amp * 32767 * std::sin(2 * M_PI * freq * i / 48000)));
    const auto heard = through(c, in);
    double worst_gain = 0, worst_thd = -1e9;
    for (int ch = 0; ch < 2; ch++) {
        double ss = 0, sc = 0, cc = 0, ys = 0, yc = 0;
        for (uint32_t i = 12000; i < 36000; i++) {
            const double w = 2 * M_PI * freq * i / 48000, s = std::sin(w), co = std::cos(w), y = heard[2 * i + ch];
            ss += s * s;
            sc += s * co;
            cc += co * co;
            ys += y * s;
            yc += y * co;
        }
        const double det = ss * cc - sc * sc, a = (ys * cc - yc * sc) / det, b = (yc * ss - ys * sc) / det;
        double res = 0, sig = 0;
        for (uint32_t i = 12000; i < 36000; i++) {
            const double w = 2 * M_PI * freq * i / 48000, fit = a * std::sin(w) + b * std::cos(w);
            const double e = heard[2 * i + ch] - fit;
            res += e * e;
            sig += fit * fit;
        }
        const double gain = 20 * std::log10(std::hypot(a, b) / (amp * 32767));
        const double thd = 10 * std::log10((res + 1e-9) / sig);
        if (std::abs(gain) > std::abs(worst_gain))
            worst_gain = gain;
        worst_thd = std::max(worst_thd, thd);
    }
    return {worst_gain, worst_thd};
}

// frequency response and distortion: each codec at its default bitrate.
// Limits as measured with the vendored versions, with a margin; the band
// edge is where each encoder's own lowpass sits at that bitrate.
static void test_response_and_distortion()
{
    const struct
    {
        AudioCodec codec;
        double band_hz;     // flat (+-0.5 dB) up to here
        double thd_n_loud;  // dB at -1 dBFS, 1 kHz, at most
        double thd_n_band;  // dB at -12 dBFS over the band, at most
    } cases[] = {
#if URDP_AAC
        {AudioCodec::Aac, 15000, -60, -45},  // fdk's lowpass at 128 kbit/s: ~15.5 kHz
#endif
        {AudioCodec::Mp3, 20000, -70, -70},
        // CELT codes high bands by their energy and shape, not the
        // waveform: a pure tone up there comes back with noise around it
        {AudioCodec::Opus, 18000, -38, -18},
    };
    const double freqs[] = {30, 50, 100, 200, 500, 1000, 2000, 5000, 8000, 10000, 12000, 15000, 16000, 18000, 20000};
    for (const auto& c : cases) {
        std::printf("%-5s", audio_codec_name(c.codec));
        for (double fr : freqs) {
            const ToneResult r = tone_through(c.codec, fr, 0.25);  // -12 dBFS
            std::printf(" %.0f:%+.2f/%.0f", fr, r.gain_db, r.thd_n_db);
            if (fr <= c.band_hz) {
                CHECK(std::abs(r.gain_db) < 0.5);
                CHECK(r.thd_n_db < c.thd_n_band);
            }
        }
        const ToneResult loud = tone_through(c.codec, 1000, 0.891);  // -1 dBFS
        const ToneResult full = tone_through(c.codec, 100, 1.0);     // full scale, low: no overflow
        std::printf("\n      -1 dBFS 1 kHz %+.2f dB, THD+N %.1f dB; 0 dBFS 100 Hz %+.2f dB, THD+N %.1f dB\n",
                    loud.gain_db, loud.thd_n_db, full.gain_db, full.thd_n_db);
        CHECK(std::abs(loud.gain_db) < 0.2 && loud.thd_n_db < c.thd_n_loud);
        CHECK(std::abs(full.gain_db) < 0.2 && full.thd_n_db < c.thd_n_loud);
    }
}

// Pre-echo: noise a codec spreads before a sudden sound (its transform
// spans the onset). Silence, then a 1 kHz burst at -6 dBFS from 0.5013 s
// (no block edge); the worst 1 ms before the onset, relative to the burst.
static void test_pre_echo()
{
    const struct
    {
        AudioCodec codec;
        double max_db, max_ms;
    } cases[] = {
#if URDP_AAC
        {AudioCodec::Aac, -40, 3},  // short blocks at the onset
#endif
        // shine has long blocks only: the noise spreads over a whole
        // granule (12 ms) before the onset
        {AudioCodec::Mp3, -40, 15},
        {AudioCodec::Opus, -30, 5},  // louder but short: masked by the burst
    };
    const uint32_t onset = 24063;
    std::vector<int16_t> in(48000 * 2, 0);
    for (uint32_t i = onset; i < 48000; i++)
        in[2 * i] = in[2 * i + 1] =
            static_cast<int16_t>(std::lround(0.5 * 32767 * std::sin(2 * M_PI * 1000 * (i - onset) / 48000)));
    for (const auto& c : cases) {
        const auto heard = through(c.codec, in);
        double worst = 0, spread_ms = 0;
        for (int ms = 1; ms <= 40; ms++) {
            double e = 0;
            for (uint32_t i = onset - ms * 48; i < onset - (ms - 1) * 48; i++)
                e += static_cast<double>(heard[2 * i]) * heard[2 * i];
            const double rms = std::sqrt(e / 48) / (0.5 * 32767 / std::sqrt(2.0));
            worst = std::max(worst, rms);
            if (rms > 0.001)  // -60 dB
                spread_ms = ms;
        }
        std::printf("%-5s pre-echo: worst 1 ms %.1f dB, above -60 dB for %.0f ms before the onset\n",
                    audio_codec_name(c.codec), 20 * std::log10(worst + 1e-12), spread_ms);
        CHECK(20 * std::log10(worst + 1e-12) < c.max_db);
        CHECK(spread_ms <= c.max_ms);
    }
}

static void test_decoders_take_garbage()
{
    uint32_t x = 12345;
    for (AudioCodec c : kLibraryCodecs) {
        AudioDecoder d(audio_wave_format(c, 48000, 2, 480));
        CHECK(d.ok());
        for (int round = 0; round < 500; round++) {
            std::vector<uint8_t> junk(1 + (x % 1500));
            for (auto& b : junk) {
                x ^= x << 13;
                x ^= x >> 17;
                x ^= x << 5;
                b = static_cast<uint8_t>(x);
            }
            if (c == AudioCodec::Mp3 && round % 3 == 0 && junk.size() > 4) {
                junk[0] = 0xFF;  // looks like a frame header
                junk[1] = 0xFB;
            }
            std::vector<int16_t> out;
            d.decode(junk.data(), junk.size(), &out);
            CHECK(out.size() <= 5760 * 2 * 8);
        }
    }
}

// The server takes what the client takes: --audio-codec is a wish. A client
// that offers only Opus to a server wishing PCM used to get no sound.
static void test_choose_format()
{
    const auto fmt = [](AudioCodec c, uint32_t rate = 48000) { return audio_wave_format(c, rate, 2, 480); };
    const WaveFormat pcm = fmt(AudioCodec::Pcm), pcm44 = fmt(AudioCodec::Pcm, 44100);
    const WaveFormat opus = fmt(AudioCodec::Opus), aac = fmt(AudioCodec::Aac);
    WaveFormat wma = pcm;
    wma.tag = 0x0161;
    const auto pick = [](const std::vector<WaveFormat>& f, bool wave2, AudioCodec want) {
        return choose_audio_format(f, wave2, want, 48000, 2);
    };
    // only Opus: Opus, whatever is wished
    AudioChoice c = pick({opus}, true, AudioCodec::Opus);
    CHECK(c.pick == 0 && c.coded && c.pcm == -1);
    c = pick({opus}, true, AudioCodec::Pcm);
    CHECK(c.pick == 0 && c.coded);
#if URDP_AAC
    // only AAC, Opus wished: AAC
    c = pick({wma, aac}, true, AudioCodec::Opus);
    CHECK(c.pick == 1 && c.coded);
#else
    // built without FDK AAC: an AAC offer is not taken, the format is unknown
    CHECK(!audio_codec_of(aac));
    CHECK(!AudioDecoder(aac).ok());
    c = pick({wma, aac}, true, AudioCodec::Opus);
    CHECK(c.pick == -1);
    c = pick({aac, pcm}, true, AudioCodec::Aac);
    CHECK(c.pick == 1 && !c.coded);
#endif
    // PCM wished and offered: PCM, before any codec
    c = pick({opus, pcm}, true, AudioCodec::Pcm);
    CHECK(c.pick == 1 && !c.coded && c.pcm == 1);
    // the wanted codec before PCM and other codecs
    c = pick({aac, pcm, opus}, true, AudioCodec::Opus);
    CHECK(c.pick == 2 && c.coded && c.pcm == 1);
#if URDP_AAC
    // PCM before a codec that is not the wanted one
    c = pick({aac, pcm44}, true, AudioCodec::Opus);
    CHECK(c.pick == 1 && !c.coded && c.pcm == 1);
#endif
    // 48 kHz PCM before 44.1 kHz
    c = pick({pcm44, pcm}, true, AudioCodec::Pcm);
    CHECK(c.pick == 1 && c.pcm == 1);
    // without Wave2 compressed formats are not sent
    c = pick({opus, pcm44}, false, AudioCodec::Opus);
    CHECK(c.pick == 1 && !c.coded);
    c = pick({opus}, false, AudioCodec::Pcm);
    CHECK(c.pick == -1);
    // nothing encodable, or mono only
    CHECK_EQ(pick({wma}, true, AudioCodec::Opus).pick, -1);
    CHECK_EQ(pick({audio_wave_format(AudioCodec::Pcm, 48000, 1, 480)}, true, AudioCodec::Pcm).pick, -1);
    CHECK_EQ(pick({}, true, AudioCodec::Opus).pick, -1);
}

int main()
{
    test_g711_known_values();
    test_formats();
    test_choose_format();
    test_round_trips();
    test_ima_index_carries_over();
    test_library_codecs();
    test_response_and_distortion();
    test_pre_echo();
    test_decoders_take_garbage();
    return test_result();
}
