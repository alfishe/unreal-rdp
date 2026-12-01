// SPDX-License-Identifier: GPL-3.0-or-later
// Makes NVENC's long-term reference marking valid H.264 for strict decoders.
//
// AVC444 encodes both views in one stream and keeps each view's last
// picture as a long-term reference: the main view's as index 0, the
// auxiliary view's as index 1 (encode/nvenc_gl.cpp). An IDR marked long-term
// sets MaxLongTermFrameIdx to 0 (H.264 8.2.5.1), and a later index 1 is only
// valid after an MMCO 4 raises it; NVENC never writes one. ffmpeg and
// VideoToolbox decode such a stream anyway, OpenH264 (FreeRDP's decoder on
// many Linux builds, urdpc's software one) loses the references and shows
// nothing until the next IDR.
//
// LtrIndexFix follows a stream picture by picture and, where a picture marks
// a long-term index above the allowed maximum before raising it, puts
// "MMCO 4, max_long_term_frame_idx_plus1 = 2" in front of its marking
// operations (in every slice of the picture). Those are 8 bits: the rest of
// the slice moves by a whole byte, its alignment (CABAC's) unchanged.
//
// Only what the slice header needs is parsed; a stream it cannot follow
// (several slice groups, weighted prediction, fields, an index above 1) is
// passed through as it is and counted in skipped(). Cheap per picture: the
// header bits are read in place; a picture is copied only when changed (once
// after each IDR).
#pragma once

#include <cstdint>
#include <map>
#include <vector>

namespace urdp {

class LtrIndexFix
{
public:
    // One access unit in Annex B (start codes), changed in place if needed.
    // True if changed.
    bool fix(std::vector<uint8_t>* au);

    // pictures changed / slices that could not be followed
    uint64_t fixed() const { return fixed_; }
    uint64_t skipped() const { return skipped_; }

private:
    struct Sps
    {
        bool ok = false;
        uint32_t chroma_format_idc = 1;
        bool separate_colour_plane = false;
        uint32_t log2_max_frame_num = 4;
        uint32_t poc_type = 0;
        uint32_t log2_max_poc_lsb = 4;
        bool delta_pic_order_always_zero = false;
        bool frame_mbs_only = true;
    };
    struct Pps
    {
        bool ok = false;
        uint32_t sps_id = 0;
        bool bottom_field_pic_order_in_frame_present = false;
        uint32_t num_ref_idx_l0_default = 1;
        uint32_t num_ref_idx_l1_default = 1;
        bool weighted_pred = false;
        uint32_t weighted_bipred_idc = 0;
        bool redundant_pic_cnt_present = false;
    };
    // What the header of a slice says about reference marking.
    struct Marking
    {
        bool idr = false;
        bool long_term_reference = false;   // IDR
        size_t mmco_bit = 0;                // RBSP bit where the operations start
        int needs = -1;                     // index above the maximum it marks first (-1: none)
        int max_after = -2;                 // MaxLongTermFrameIdx after it (-2: unchanged, -1: none)
    };

    void parse_sps(const uint8_t* p, size_t n);
    void parse_pps(const uint8_t* p, size_t n);
    // false: not a slice this can follow
    bool parse_slice(const uint8_t* p, size_t n, int nal_type, int ref_idc, Marking* m);

    std::map<uint32_t, Sps> sps_;
    std::map<uint32_t, Pps> pps_;
    // MaxLongTermFrameIdx: -1 "no long-term frame indices"
    int max_lt_idx_ = -1;
    uint64_t fixed_ = 0;
    uint64_t skipped_ = 0;
};

}  // namespace urdp
