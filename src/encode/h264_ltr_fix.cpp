// SPDX-License-Identifier: GPL-3.0-or-later
#include "encode/h264_ltr_fix.h"

#include <algorithm>

namespace urdp {

namespace {

// RBSP of (the start of) a NAL unit: emulation prevention bytes removed
std::vector<uint8_t> unescape(const uint8_t* p, size_t n)
{
    std::vector<uint8_t> out;
    out.reserve(n);
    int zeros = 0;
    for (size_t i = 0; i < n; i++) {
        if (zeros >= 2 && p[i] == 3) {
            zeros = 0;
            continue;
        }
        zeros = p[i] == 0 ? zeros + 1 : 0;
        out.push_back(p[i]);
    }
    return out;
}

void escape(const std::vector<uint8_t>& rbsp, std::vector<uint8_t>* out)
{
    int zeros = 0;
    for (uint8_t b : rbsp) {
        if (zeros >= 2 && b <= 3) {
            out->push_back(3);
            zeros = 0;
        }
        out->push_back(b);
        zeros = b == 0 ? zeros + 1 : 0;
    }
    if (!rbsp.empty() && rbsp.back() == 0)
        out->push_back(3);
}

class Bits
{
public:
    Bits(const std::vector<uint8_t>& b, size_t bit = 0) : b_(b), pos_(bit) {}
    bool bad() const { return bad_; }
    size_t pos() const { return pos_; }
    uint32_t u(int n)
    {
        uint32_t v = 0;
        for (int i = 0; i < n; i++) {
            if (pos_ >= b_.size() * 8) {
                bad_ = true;
                return 0;
            }
            v = (v << 1) | ((b_[pos_ / 8] >> (7 - pos_ % 8)) & 1u);
            pos_++;
        }
        return v;
    }
    uint32_t ue()
    {
        int lz = 0;
        while (!bad_ && u(1) == 0)
            if (++lz > 31) {
                bad_ = true;
                return 0;
            }
        if (bad_)
            return 0;
        return lz == 0 ? 0 : ((1u << lz) - 1) + u(lz);
    }
    int32_t se()
    {
        const uint32_t k = ue();
        return k & 1 ? static_cast<int32_t>((k + 1) / 2) : -static_cast<int32_t>(k / 2);
    }

private:
    const std::vector<uint8_t>& b_;
    size_t pos_;
    bool bad_ = false;
};

// the slice header comes first; a few hundred bytes hold any we can follow
constexpr size_t kHeaderBytes = 512;

// MMCO 4 with max_long_term_frame_idx_plus1 = 2: ue(4) = 00101, ue(2) = 011
constexpr uint8_t kMmco4Max1 = 0x2B;

struct Nal
{
    size_t start;  // the start code
    size_t data;   // the NAL header byte
    size_t end;
};

std::vector<Nal> split(const std::vector<uint8_t>& au)
{
    std::vector<Nal> nals;
    const size_t n = au.size();
    size_t i = 0;
    auto next_code = [&](size_t from, size_t* code) {
        for (size_t k = from; k + 3 <= n; k++)
            if (au[k] == 0 && au[k + 1] == 0 && au[k + 2] == 1) {
                *code = k > from && au[k - 1] == 0 ? k - 1 : k;
                return k + 3;
            }
        *code = n;
        return n;
    };
    size_t code = 0;
    size_t data = next_code(0, &code);
    while (data < n) {
        Nal nal{code, data, n};
        i = next_code(data, &code);
        nal.end = code;
        while (nal.end > nal.data && au[nal.end - 1] == 0)
            nal.end--;  // trailing zero bytes
        nals.push_back(nal);
        data = i;
    }
    return nals;
}

}  // namespace

void LtrIndexFix::parse_sps(const uint8_t* p, size_t n)
{
    const auto rbsp = unescape(p, std::min(n, kHeaderBytes));
    Bits b(rbsp, 8);
    Sps s;
    const uint32_t profile = b.u(8);
    b.u(16);  // constraint flags, level
    const uint32_t id = b.ue();
    if (profile == 100 || profile == 110 || profile == 122 || profile == 244 || profile == 44 || profile == 83 ||
        profile == 86 || profile == 118 || profile == 128 || profile == 138 || profile == 139 || profile == 134 ||
        profile == 135) {
        s.chroma_format_idc = b.ue();
        if (s.chroma_format_idc == 3)
            s.separate_colour_plane = b.u(1);
        b.ue();  // bit depths
        b.ue();
        b.u(1);  // qpprime_y_zero_transform_bypass
        if (b.u(1)) {  // scaling matrices
            const int lists = s.chroma_format_idc != 3 ? 8 : 12;
            for (int i = 0; i < lists && !b.bad(); i++) {
                if (!b.u(1))
                    continue;
                const int size = i < 6 ? 16 : 64;
                int last = 8, next = 8;
                for (int j = 0; j < size && !b.bad(); j++) {
                    if (next != 0)
                        next = (last + b.se() + 256) % 256;
                    last = next == 0 ? last : next;
                }
            }
        }
    }
    s.log2_max_frame_num = b.ue() + 4;
    s.poc_type = b.ue();
    if (s.poc_type == 0) {
        s.log2_max_poc_lsb = b.ue() + 4;
    } else if (s.poc_type == 1) {
        s.delta_pic_order_always_zero = b.u(1);
        b.se();
        b.se();
        const uint32_t cycle = b.ue();
        for (uint32_t i = 0; i < cycle && i < 256 && !b.bad(); i++)
            b.se();
    }
    b.ue();    // max_num_ref_frames
    b.u(1);    // gaps_in_frame_num_value_allowed
    b.ue();    // width
    b.ue();    // height
    s.frame_mbs_only = b.u(1);
    s.ok = !b.bad() && id < 32 && s.log2_max_frame_num <= 16 && s.log2_max_poc_lsb <= 16;
    sps_[id] = s;
}

void LtrIndexFix::parse_pps(const uint8_t* p, size_t n)
{
    const auto rbsp = unescape(p, std::min(n, kHeaderBytes));
    Bits b(rbsp, 8);
    Pps s;
    const uint32_t id = b.ue();
    s.sps_id = b.ue();
    b.u(1);  // entropy_coding_mode
    s.bottom_field_pic_order_in_frame_present = b.u(1);
    const bool groups = b.ue() != 0;
    s.num_ref_idx_l0_default = b.ue() + 1;
    s.num_ref_idx_l1_default = b.ue() + 1;
    s.weighted_pred = b.u(1);
    s.weighted_bipred_idc = b.u(2);
    b.se();  // pic_init_qp, pic_init_qs, chroma_qp_index_offset
    b.se();
    b.se();
    b.u(1);  // deblocking_filter_control_present
    b.u(1);  // constrained_intra_pred
    s.redundant_pic_cnt_present = b.u(1);
    s.ok = !b.bad() && !groups && id < 256;
    pps_[id] = s;
}

bool LtrIndexFix::parse_slice(const uint8_t* p, size_t n, int nal_type, int ref_idc, Marking* m)
{
    const auto rbsp = unescape(p, std::min(n, kHeaderBytes));
    Bits b(rbsp, 8);
    b.ue();  // first_mb_in_slice
    const uint32_t type = b.ue() % 5;
    const auto pi = pps_.find(b.ue());
    if (b.bad() || pi == pps_.end() || !pi->second.ok)
        return false;
    const Pps& pps = pi->second;
    const auto si = sps_.find(pps.sps_id);
    if (si == sps_.end() || !si->second.ok)
        return false;
    const Sps& sps = si->second;
    const bool P = type == 0 || type == 3, B = type == 1;
    if (sps.separate_colour_plane)
        b.u(2);
    b.u(static_cast<int>(sps.log2_max_frame_num));
    if (!sps.frame_mbs_only && b.u(1))
        return false;  // a field
    m->idr = nal_type == 5;
    if (m->idr)
        b.ue();  // idr_pic_id
    if (sps.poc_type == 0) {
        b.u(static_cast<int>(sps.log2_max_poc_lsb));
        if (pps.bottom_field_pic_order_in_frame_present)
            b.se();
    } else if (sps.poc_type == 1 && !sps.delta_pic_order_always_zero) {
        b.se();
        if (pps.bottom_field_pic_order_in_frame_present)
            b.se();
    }
    if (pps.redundant_pic_cnt_present)
        b.ue();
    if (B)
        b.u(1);  // direct_spatial_mv_pred
    if (P || B) {
        if (b.u(1)) {  // num_ref_idx_active_override
            b.ue();
            if (B)
                b.ue();
        }
    }
    // ref_pic_list_modification
    for (int list = 0; list < (B ? 2 : P ? 1 : 0); list++) {
        if (!b.u(1))
            continue;
        for (int k = 0;; k++) {
            const uint32_t idc = b.ue();
            if (idc == 3)
                break;
            if (idc > 3 || k > 64 || b.bad())
                return false;
            b.ue();  // abs_diff_pic_num_minus1 or long_term_pic_num
        }
    }
    if ((pps.weighted_pred && P) || (pps.weighted_bipred_idc == 1 && B))
        return false;  // pred_weight_table: NVENC's is off
    if (ref_idc == 0)
        return !b.bad();
    if (m->idr) {
        b.u(1);  // no_output_of_prior_pics
        m->long_term_reference = b.u(1);
        m->max_after = m->long_term_reference ? 0 : -1;
        return !b.bad();
    }
    if (!b.u(1))  // adaptive_ref_pic_marking_mode
        return !b.bad();
    m->mmco_bit = b.pos();
    // the operations, against the maximum as it is, and as it would be with
    // the MMCO 4 in front
    int cur = max_lt_idx_, fixed = 1;
    for (int k = 0;; k++) {
        const uint32_t op = b.ue();
        if (op == 0)
            break;
        if (op > 6 || k > 64 || b.bad())
            return false;
        if (op == 1 || op == 3)
            b.ue();  // difference_of_pic_nums_minus1
        if (op == 2)
            b.ue();  // long_term_pic_num
        if (op == 3 || op == 6) {
            const int idx = static_cast<int>(b.ue());
            if (idx > cur && m->needs < 0)
                m->needs = idx;
            if (idx > fixed && m->needs >= 0)
                m->needs = std::max(m->needs, idx);
        }
        if (op == 4)
            cur = fixed = static_cast<int>(b.ue()) - 1;
        if (op == 5)
            cur = fixed = -1;
    }
    if (b.bad())
        return false;
    m->max_after = m->needs >= 0 ? fixed : cur;
    return true;
}

bool LtrIndexFix::fix(std::vector<uint8_t>* au)
{
    const std::vector<Nal> nals = split(*au);
    // the slices to change, and the maximum after the picture
    std::vector<std::pair<size_t, size_t>> inserts;  // NAL index, RBSP bit
    int max_after = -2;
    for (size_t i = 0; i < nals.size(); i++) {
        const uint8_t* p = au->data() + nals[i].data;
        const size_t n = nals[i].end - nals[i].data;
        if (n < 2)
            continue;
        const int type = p[0] & 0x1F, ref_idc = (p[0] >> 5) & 3;
        if (type == 7) {
            parse_sps(p, n);
        } else if (type == 8) {
            parse_pps(p, n);
        } else if (type == 1 || type == 5) {
            Marking m;
            if (!parse_slice(p, n, type, ref_idc, &m)) {
                skipped_++;
                continue;
            }
            if (m.max_after != -2)
                max_after = m.max_after;
            if (m.needs >= 0) {
                if (m.needs > 1) {
                    skipped_++;  // more than one more index: not made here
                    continue;
                }
                inserts.emplace_back(i, m.mmco_bit);
            }
        }
    }
    if (max_after != -2)
        max_lt_idx_ = max_after;
    if (inserts.empty())
        return false;

    std::vector<uint8_t> out;
    out.reserve(au->size() + 16 * inserts.size());
    size_t copied = 0, next = 0;
    for (size_t i = 0; i < nals.size(); i++) {
        if (next >= inserts.size() || inserts[next].first != i)
            continue;
        const Nal& nal = nals[i];
        const size_t bit = inserts[next++].second;
        out.insert(out.end(), au->begin() + static_cast<long>(copied), au->begin() + static_cast<long>(nal.data));
        const std::vector<uint8_t> rbsp = unescape(au->data() + nal.data, nal.end - nal.data);
        // the bits before, the 8 new ones, the rest: each later bit keeps
        // its position in its byte
        std::vector<uint8_t> moved(rbsp.size() + 1);
        const size_t byte = bit / 8;
        const int shift = static_cast<int>(bit % 8);
        std::copy(rbsp.begin(), rbsp.begin() + static_cast<long>(byte), moved.begin());
        const uint8_t head = shift ? static_cast<uint8_t>(rbsp[byte] & (0xFF00 >> shift)) : 0;
        moved[byte] = static_cast<uint8_t>(head | (kMmco4Max1 >> shift));
        moved[byte + 1] = static_cast<uint8_t>(shift ? (kMmco4Max1 << (8 - shift)) : 0);
        moved[byte + 1] = static_cast<uint8_t>(moved[byte + 1] | (rbsp[byte] & (0xFF >> shift)));
        std::copy(rbsp.begin() + static_cast<long>(byte) + 1, rbsp.end(), moved.begin() + static_cast<long>(byte) + 2);
        escape(moved, &out);
        copied = nal.end;
    }
    out.insert(out.end(), au->begin() + static_cast<long>(copied), au->end());
    au->swap(out);
    fixed_++;
    return true;
}

}  // namespace urdp
