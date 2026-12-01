// SPDX-License-Identifier: GPL-3.0-or-later
// LtrIndexFix (encode/h264_ltr_fix.h):
//
// - made-up streams: an IDR marked long-term, then a picture marking index 1
//   with no MMCO 4 before; the fix puts "MMCO 4, plus1 = 2" in front of its
//   operations, bit for bit what a writer makes with it there, at every bit
//   offset (frame_num of 4 to 11 bits moves the operations) and with slice
//   data that needs emulation prevention; once only: later pictures and an
//   index already allowed stay as they are; after the next IDR again;
// - an index above 1, or one following an MMCO 4 already, is left alone;
// - the AVC444 stream of the unreal-rdp server's NVENC
//   (tests/data/h264/nvenc_avc444_ltr.h264, as NVENC wrote it): one picture
//   changed, and ffmpeg decodes it to the very same pictures (the slice data
//   untouched); a second pass changes nothing. Skipped (77) without ffmpeg.
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "check.h"
#include "encode/h264_ltr_fix.h"

using namespace urdp;

namespace {

constexpr int kSkip = 77;

class Writer
{
public:
    void u(uint32_t v, int n)
    {
        for (int i = n - 1; i >= 0; i--)
            bit((v >> i) & 1);
    }
    void ue(uint32_t v)
    {
        const uint32_t x = v + 1;
        int len = 0;
        while ((x >> len) > 1)
            len++;
        u(0, len);
        u(x, len + 1);
    }
    void bit(uint32_t b)
    {
        if (n_ % 8 == 0)
            b_.push_back(0);
        if (b)
            b_.back() |= static_cast<uint8_t>(0x80 >> (n_ % 8));
        n_++;
    }
    void trailing()
    {
        bit(1);
        while (n_ % 8)
            bit(0);
    }
    size_t bits() const { return n_; }
    const std::vector<uint8_t>& bytes() const { return b_; }

private:
    std::vector<uint8_t> b_;
    size_t n_ = 0;
};

void escape_into(const std::vector<uint8_t>& rbsp, std::vector<uint8_t>* out)
{
    out->insert(out->end(), {0, 0, 0, 1});
    int zeros = 0;
    for (uint8_t b : rbsp) {
        if (zeros >= 2 && b <= 3) {
            out->push_back(3);
            zeros = 0;
        }
        out->push_back(b);
        zeros = b == 0 ? zeros + 1 : 0;
    }
}

std::vector<uint8_t> sps(int log2_frame_num)
{
    Writer w;
    w.u(0x67, 8);  // nal_ref_idc 3, SPS
    w.u(66, 8);    // baseline
    w.u(0, 16);
    w.ue(0);  // id
    w.ue(static_cast<uint32_t>(log2_frame_num - 4));
    w.ue(2);  // poc type 2
    w.ue(3);  // max_num_ref_frames
    w.u(0, 1);
    w.ue(19);  // 320 wide
    w.ue(14);
    w.u(1, 1);  // frame_mbs_only
    w.u(0, 1);  // direct_8x8
    w.u(0, 1);  // cropping
    w.u(0, 1);  // vui
    w.trailing();
    std::vector<uint8_t> out;
    escape_into(w.bytes(), &out);
    return out;
}

std::vector<uint8_t> pps()
{
    Writer w;
    w.u(0x68, 8);
    w.ue(0);
    w.ue(0);
    w.u(1, 1);  // CABAC
    w.u(0, 1);
    w.ue(0);  // slice groups
    w.ue(0);
    w.ue(0);
    w.u(0, 1);
    w.u(0, 2);
    w.ue(0);  // qp etc. as se(0)
    w.ue(0);
    w.ue(0);
    w.u(1, 1);
    w.u(0, 1);
    w.u(0, 1);
    w.trailing();
    std::vector<uint8_t> out;
    escape_into(w.bytes(), &out);
    return out;
}

// slice data that needs emulation prevention, CABAC-aligned
void payload(Writer& w, int seed)
{
    while (w.bits() % 8)
        w.bit(1);  // cabac_alignment_one_bit
    // every byte that needs an emulation prevention byte after two zeros
    for (uint32_t b : {0u, 0u, 0u, 0u, 0u, 1u, 0u, 0u, 2u, 0u, 0u, 3u, 0u, 0u, 4u, 0u, 0u})
        w.u(b, 8);
    for (int i = 0; i < 40; i++)
        w.u(static_cast<uint32_t>((seed * 31 + i * 17) & 0xFF), 8);
    w.trailing();
}

// IDR marked long-term
std::vector<uint8_t> idr(int log2_frame_num, int seed)
{
    Writer w;
    w.u(0x65, 8);
    w.ue(0);  // first_mb
    w.ue(7);  // I, all
    w.ue(0);  // pps
    w.u(0, log2_frame_num);
    w.ue(0);   // idr_pic_id
    w.u(0, 1);  // no_output_of_prior_pics
    w.u(1, 1);  // long_term_reference_flag
    w.ue(0);    // slice_qp_delta
    payload(w, seed);
    std::vector<uint8_t> out;
    escape_into(w.bytes(), &out);
    return out;
}

// a P picture marking itself long-term `idx` (with MMCO 4 = plus1 first if
// plus1 > 0), with a list modification to long-term 0 if `modify`
std::vector<uint8_t> p_slice(int log2_frame_num, uint32_t frame_num, uint32_t idx, uint32_t plus1, bool modify,
                             int seed)
{
    Writer w;
    w.u(0x41, 8);  // nal_ref_idc 2, non-IDR
    w.ue(0);
    w.ue(5);  // P, all
    w.ue(0);
    w.u(frame_num, log2_frame_num);
    w.u(0, 1);  // num_ref_idx_active_override
    w.u(modify, 1);
    if (modify) {
        w.ue(2);
        w.ue(0);
        w.ue(3);
    }
    w.u(1, 1);  // adaptive_ref_pic_marking
    if (plus1) {
        w.ue(4);
        w.ue(plus1);
    }
    w.ue(6);
    w.ue(idx);
    w.ue(0);
    w.ue(0);  // cabac_init_idc
    w.ue(0);  // slice_qp_delta
    payload(w, seed);
    std::vector<uint8_t> out;
    escape_into(w.bytes(), &out);
    return out;
}

std::vector<uint8_t> cat(std::initializer_list<std::vector<uint8_t>> parts)
{
    std::vector<uint8_t> out;
    for (const auto& p : parts)
        out.insert(out.end(), p.begin(), p.end());
    return out;
}

void test_made_up()
{
    for (int log2 = 4; log2 <= 11; log2++) {
        for (bool modify : {false, true}) {
            LtrIndexFix fix;
            std::vector<uint8_t> au = cat({sps(log2), pps(), idr(log2, 1)});
            const std::vector<uint8_t> au0 = au;
            CHECK(!fix.fix(&au) && au == au0);
            // the auxiliary view's first picture: index 1, not allowed yet
            au = p_slice(log2, 1, 1, 0, modify, 2);
            CHECK(fix.fix(&au));
            CHECK(au == p_slice(log2, 1, 1, 2, modify, 2));
            // the main view's, then the auxiliary one's: allowed now
            au = p_slice(log2, 2, 0, 0, modify, 3);
            std::vector<uint8_t> want = au;
            CHECK(!fix.fix(&au) && au == want);
            au = p_slice(log2, 3, 1, 0, modify, 4);
            want = au;
            CHECK(!fix.fix(&au) && au == want);
            // a new IDR: from 0 again
            au = idr(log2, 5);
            CHECK(!fix.fix(&au));
            au = p_slice(log2, 1, 1, 0, modify, 6);
            CHECK(fix.fix(&au) && au == p_slice(log2, 1, 1, 2, modify, 6));
            CHECK_EQ(fix.fixed(), uint64_t{2});
            CHECK_EQ(fix.skipped(), uint64_t{0});
        }
    }
    // an index above 1: left alone, counted
    LtrIndexFix fix;
    std::vector<uint8_t> au = cat({sps(4), pps(), idr(4, 1)});
    fix.fix(&au);
    au = p_slice(4, 1, 2, 0, false, 2);
    std::vector<uint8_t> want = au;
    CHECK(!fix.fix(&au) && au == want && fix.skipped() == 1);
    // the stream raises the maximum itself: nothing to add
    LtrIndexFix own;
    au = cat({sps(4), pps(), idr(4, 1)});
    own.fix(&au);
    au = p_slice(4, 1, 1, 2, false, 2);
    want = au;
    CHECK(!own.fix(&au) && au == want && own.skipped() == 0);
    // without parameter sets nothing is known: left alone
    LtrIndexFix blind;
    au = p_slice(4, 1, 1, 0, false, 2);
    want = au;
    CHECK(!blind.fix(&au) && au == want && blind.skipped() == 1);
}

std::vector<uint8_t> read_file(const std::string& path)
{
    std::vector<uint8_t> b;
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f)
        return b;
    uint8_t buf[4096];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0)
        b.insert(b.end(), buf, buf + n);
    std::fclose(f);
    return b;
}

std::string run(const std::string& cmd)
{
    std::string out;
    FILE* p = popen(cmd.c_str(), "r");
    if (!p)
        return out;
    char buf[65536];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, p)) > 0)
        out.append(buf, n);
    pclose(p);
    return out;
}

// the stream's pictures: parameter sets go with the picture after them, one
// slice a picture (NVENC's)
std::vector<std::vector<uint8_t>> pictures(const std::vector<uint8_t>& s)
{
    // NAL starts (their start code's first byte) and types
    std::vector<std::pair<size_t, int>> nals;
    for (size_t k = 0; k + 3 < s.size(); k++)
        if (s[k] == 0 && s[k + 1] == 0 && s[k + 2] == 1) {
            nals.emplace_back(k > 0 && s[k - 1] == 0 ? k - 1 : k, s[k + 3] & 0x1F);
            k += 2;
        }
    std::vector<std::vector<uint8_t>> out;
    size_t from = nals.empty() ? s.size() : nals[0].first;
    for (size_t i = 0; i < nals.size(); i++) {
        const int type = nals[i].second;
        if (type == 1 || type == 5) {
            const size_t end = i + 1 < nals.size() ? nals[i + 1].first : s.size();
            out.emplace_back(s.begin() + static_cast<long>(from), s.begin() + static_cast<long>(end));
            from = end;
        }
    }
    return out;
}

bool test_nvenc_stream()
{
    if (std::system("ffmpeg -version >/dev/null 2>&1") != 0)
        return false;
    const std::string src = std::string(URDP_TEST_DATA_DIR) + "/h264/nvenc_avc444_ltr.h264";
    const std::vector<uint8_t> in = read_file(src);
    CHECK(!in.empty());
    const auto pics = pictures(in);
    CHECK_EQ(pics.size(), size_t{16});
    LtrIndexFix fix;
    std::vector<uint8_t> out;
    int changed = 0, at = -1;
    for (size_t i = 0; i < pics.size(); i++) {
        auto p = pics[i];
        if (fix.fix(&p))
            changed++, at = static_cast<int>(i);
        out.insert(out.end(), p.begin(), p.end());
    }
    // the auxiliary view's first picture, after the IDR
    CHECK_EQ(changed, 1);
    CHECK_EQ(at, 1);
    CHECK_EQ(fix.skipped(), uint64_t{0});
    CHECK_EQ(out.size(), in.size() + 1);
    // a second pass: nothing left to change
    LtrIndexFix again;
    for (const auto& p : pictures(out)) {
        auto q = p;
        CHECK(!again.fix(&q));
    }
    FILE* f = std::fopen("h264_ltr_fixed.h264", "wb");
    CHECK(f != nullptr);
    if (f) {
        std::fwrite(out.data(), 1, out.size(), f);
        std::fclose(f);
    }
    const std::string dec = " -fps_mode passthrough -f rawvideo -pix_fmt yuv420p - 2>/dev/null";
    const std::string a = run("ffmpeg -v error -f h264 -i " + src + dec);
    const std::string b = run("ffmpeg -v error -f h264 -i h264_ltr_fixed.h264" + dec);
    CHECK_EQ(a.size(), size_t{1008} * 128 * 3 / 2 * 16);
    CHECK(a == b);
    std::remove("h264_ltr_fixed.h264");
    return true;
}

}  // namespace

int main()
{
    test_made_up();
    if (!test_nvenc_stream() && g_failures == 0) {
        std::printf("skipped: no ffmpeg (the NVENC stream)\n");
        return kSkip;
    }
    return test_result();
}
