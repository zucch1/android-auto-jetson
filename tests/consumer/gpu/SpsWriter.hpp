// SPDX-License-Identifier: GPL-3.0-or-later
// Builds H.264 and H.265 sequence parameter sets (NAL header included, with
// emulation prevention) from chosen fields, after the ITU-T syntax tables, for
// the parser tests and the reorder gate (docs/gpu-video.md §8 "Decoder input
// mode"). A TEST helper: only the fields the tests vary are parameters.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <initializer_list>
#include <optional>
#include <utility>
#include <vector>

namespace aa::consumer::gpu::test {

class BitWriter final {
public:
    void u(unsigned width, std::uint32_t value) {
        for (unsigned i = width; i > 0; --i) {
            bit(((value >> (i - 1)) & 1U) != 0);
        }
    }
    void flag(bool value) { bit(value); }
    void ue(std::uint32_t value) {
        const std::uint64_t code = std::uint64_t{value} + 1;
        unsigned length = 0;
        while ((code >> length) > 1) {
            ++length;
        }
        u(length, 0);
        for (unsigned i = length + 1; i > 0; --i) {
            bit(((code >> (i - 1)) & 1U) != 0);
        }
    }
    void se(std::int32_t value) { ue(value > 0 ? static_cast<std::uint32_t>(2 * value - 1) : static_cast<std::uint32_t>(-2 * value)); }
    void align_zero() {
        while (count_ % 8 != 0) {
            bit(false);
        }
    }
    // rbsp_trailing_bits, then the emulation-prevented payload.
    [[nodiscard]] std::vector<std::uint8_t> rbsp() const {
        BitWriter copy = *this;
        copy.bit(true);
        while (copy.count_ % 8 != 0) {
            copy.bit(false);
        }
        std::vector<std::uint8_t> out;
        unsigned zeros = 0;
        for (const std::uint8_t byte : copy.bytes_) {
            if (zeros >= 2 && byte <= 3) {
                out.push_back(3);
                zeros = 0;
            }
            out.push_back(byte);
            zeros = byte == 0 ? zeros + 1 : 0;
        }
        return out;
    }

private:
    void bit(bool value) {
        if (count_ % 8 == 0) {
            bytes_.push_back(0);
        }
        if (value) {
            bytes_.back() = static_cast<std::uint8_t>(bytes_.back() | (0x80U >> (count_ % 8)));
        }
        ++count_;
    }
    std::vector<std::uint8_t> bytes_;
    std::size_t count_{};
};

struct H264Sps {
    std::uint8_t profile_idc{77}; // main: B slices allowed
    std::uint8_t constraints{0}; // constraint_set flags and reserved bits
    std::uint8_t level_idc{31};
    std::uint32_t poc_type{0};
    std::uint32_t max_num_ref_frames{1};
    std::uint32_t log2_max_frame_num_minus4{0};
    std::optional<std::int32_t> scaling_delta{}; // profile 100: one 4x4 list of this delta
    std::uint32_t width_mbs{80};  // 1280
    std::uint32_t height_mbs{45}; // 720
    bool vui{true};
    std::optional<std::uint32_t> aspect_ratio_idc{};
    std::uint32_t video_format{5};
    std::uint32_t chroma_loc{0}; // 0: not signalled
    bool timing{true};
    std::uint32_t time_scale{60};
    bool nal_hrd{false};
    bool vcl_hrd{false};
    std::uint32_t cpb_cnt_minus1{0};
    bool restriction{true};
    std::uint32_t max_num_reorder{2};
    std::uint32_t max_dec_frame_buffering{4};
    std::uint32_t max_mv_length{16};
};

// seq_parameter_set_rbsp() with sps_id 0, BT.709 limited colour.
inline std::vector<std::uint8_t> h264_sps(const H264Sps& sps) {
    BitWriter w;
    w.u(8, sps.profile_idc);
    w.u(8, sps.constraints);
    w.u(8, sps.level_idc);
    w.ue(0); // seq_parameter_set_id
    if (sps.profile_idc == 100) {
        w.ue(1);       // chroma_format_idc
        w.ue(0);       // bit_depth_luma_minus8
        w.ue(0);       // bit_depth_chroma_minus8
        w.flag(false); // qpprime_y_zero_transform_bypass_flag
        w.flag(sps.scaling_delta.has_value()); // seq_scaling_matrix_present_flag
        if (sps.scaling_delta) {
            w.flag(true); // seq_scaling_list_present_flag[0]
            for (unsigned i = 0; i < 16; ++i) {
                w.se(i == 0 ? *sps.scaling_delta : 0);
            }
            w.u(7, 0); // the other lists
        }
    }
    w.ue(sps.log2_max_frame_num_minus4);
    w.ue(sps.poc_type);
    if (sps.poc_type == 0) {
        w.ue(2); // log2_max_pic_order_cnt_lsb_minus4
    } else if (sps.poc_type == 1) {
        w.flag(false); // delta_pic_order_always_zero_flag
        w.se(0);
        w.se(0);
        w.ue(1);
        w.se(2);
    }
    w.ue(sps.max_num_ref_frames);
    w.flag(false); // gaps_in_frame_num_value_allowed_flag
    w.ue(sps.width_mbs - 1);
    w.ue(sps.height_mbs - 1);
    w.flag(true);  // frame_mbs_only_flag
    w.flag(true);  // direct_8x8_inference_flag
    w.flag(false); // frame_cropping_flag
    w.flag(sps.vui);
    if (sps.vui) {
        w.flag(sps.aspect_ratio_idc.has_value()); // aspect_ratio_info_present_flag
        if (sps.aspect_ratio_idc) {
            w.u(8, *sps.aspect_ratio_idc);
            if (*sps.aspect_ratio_idc == 255) {
                w.u(32, 0x00010001); // sar_width, sar_height
            }
        }
        w.flag(false); // overscan_info_present_flag
        w.flag(true);  // video_signal_type_present_flag
        w.u(3, sps.video_format);
        w.flag(false); // video_full_range_flag
        w.flag(true);  // colour_description_present_flag
        w.u(8, 1);
        w.u(8, 1);
        w.u(8, 1);
        w.flag(sps.chroma_loc != 0);
        if (sps.chroma_loc != 0) {
            w.ue(sps.chroma_loc);
            w.ue(sps.chroma_loc);
        }
        w.flag(sps.timing);
        if (sps.timing) {
            w.u(32, 1);
            w.u(32, sps.time_scale);
            w.flag(false);
        }
        const auto hrd = [&w, &sps] {
            w.ue(sps.cpb_cnt_minus1);
            w.u(4, 0); // bit_rate_scale
            w.u(4, 0); // cpb_size_scale
            for (std::uint32_t i = 0; i <= std::min<std::uint32_t>(sps.cpb_cnt_minus1, 31); ++i) {
                w.ue(1000); // bit_rate_value_minus1
                w.ue(2000); // cpb_size_value_minus1
                w.flag(false);
            }
            w.u(20, 0x5aa5a); // the four 5-bit fields
        };
        w.flag(sps.nal_hrd);
        if (sps.nal_hrd) {
            hrd();
        }
        w.flag(sps.vcl_hrd);
        if (sps.vcl_hrd) {
            hrd();
        }
        if (sps.nal_hrd || sps.vcl_hrd) {
            w.flag(false); // low_delay_hrd_flag
        }
        w.flag(false); // pic_struct_present_flag
        w.flag(sps.restriction);
        if (sps.restriction) {
            w.flag(true); // motion_vectors_over_pic_boundaries_flag
            w.ue(2);
            w.ue(1);
            w.ue(sps.max_mv_length);
            w.ue(sps.max_mv_length);
            w.ue(sps.max_num_reorder);
            w.ue(sps.max_dec_frame_buffering);
        }
    }
    std::vector<std::uint8_t> nal{0x67};
    const auto payload = w.rbsp();
    nal.insert(nal.end(), payload.begin(), payload.end());
    return nal;
}

// A Baseline (CAVLC) PPS of ID `id` (0 unless given) on SPS `sps_id` (0 unless given).
inline std::vector<std::uint8_t> h264_pps(bool redundant_pic_cnt_present = false, std::uint32_t id = 0,
                                          bool bottom_poc_present = false, std::uint32_t sps_id = 0) {
    BitWriter w;
    w.ue(id);      // pic_parameter_set_id
    w.ue(sps_id);  // seq_parameter_set_id
    w.flag(false); // entropy_coding_mode_flag
    w.flag(bottom_poc_present); // bottom_field_pic_order_in_frame_present_flag
    w.ue(0);       // num_slice_groups_minus1
    w.ue(0);       // num_ref_idx_l0_default_active_minus1
    w.ue(0);       // num_ref_idx_l1_default_active_minus1
    w.u(3, 0);     // weighted_pred_flag, weighted_bipred_idc
    w.se(0);       // pic_init_qp_minus26
    w.se(0);       // pic_init_qs_minus26
    w.se(0);       // chroma_qp_index_offset
    w.u(2, 0);     // deblocking control, constrained intra
    w.flag(redundant_pic_cnt_present);
    std::vector<std::uint8_t> nal{0x68};
    const auto payload = w.rbsp();
    nal.insert(nal.end(), payload.begin(), payload.end());
    return nal;
}

// A whole 16x16 picture as one I_PCM macroblock of flat grey `luma`, for an
// H264Sps of 1x1 macroblocks with POC type 0.
inline std::vector<std::uint8_t> h264_intra_picture(bool idr, bool reference, std::uint32_t frame_num,
                                                    std::uint32_t poc_lsb, std::uint8_t luma) {
    BitWriter w;
    w.ue(0);            // first_mb_in_slice
    w.ue(7);            // slice_type: I
    w.ue(0);            // pic_parameter_set_id
    w.u(4, frame_num);
    if (idr) {
        w.ue(0); // idr_pic_id
    }
    w.u(6, poc_lsb);
    if (idr) {
        w.u(2, 0); // no_output_of_prior_pics, long_term_reference
    } else if (reference) {
        w.flag(false); // adaptive_ref_pic_marking_mode_flag
    }
    w.se(0);  // slice_qp_delta
    w.ue(25); // mb_type: I_PCM
    w.align_zero();
    for (unsigned i = 0; i < 384; ++i) {
        w.u(8, i < 256 ? luma : 128U);
    }
    std::vector<std::uint8_t> nal{static_cast<std::uint8_t>((reference ? 0x20U : 0U) | (idr ? 5U : 1U))};
    const auto payload = w.rbsp();
    nal.insert(nal.end(), payload.begin(), payload.end());
    return nal;
}

// The header of an H.264 P or IDR slice of an H264Sps with frame_num of
// `frame_num_bits` and POC type 0 with `poc_lsb_bits` (0: POC type 2), then
// bytes that stand for the slice data: all the inspection reads is the header.
struct H264Slice {
    std::uint32_t first_mb{0};
    bool idr{false};
    bool reference{true};
    std::uint32_t frame_num{1};
    std::uint32_t idr_pic_id{0};
    std::uint32_t poc_lsb{2};
    std::uint32_t pps_id{0};
    unsigned frame_num_bits{4};
    unsigned poc_lsb_bits{6};
    std::optional<std::int32_t> delta_bottom{}; // behind the POC lsb, for a PPS with the flag
    std::optional<std::uint32_t> redundant_pic_cnt{}; // for a PPS with redundant_pic_cnt_present_flag
    std::uint8_t data{0xa5}; // the first byte that stands for the slice data
};
inline std::vector<std::uint8_t> h264_slice(const H264Slice& slice) {
    BitWriter w;
    w.ue(slice.first_mb);
    w.ue(slice.idr ? 7 : 5); // slice_type: I or P
    w.ue(slice.pps_id);
    w.u(slice.frame_num_bits, slice.frame_num);
    if (slice.idr) {
        w.ue(slice.idr_pic_id);
    }
    w.u(slice.poc_lsb_bits, slice.poc_lsb);
    if (slice.delta_bottom) {
        w.se(*slice.delta_bottom);
    }
    if (slice.redundant_pic_cnt) {
        w.ue(*slice.redundant_pic_cnt);
    }
    w.u(8, slice.data); // slice data
    w.u(8, 0x5a);
    std::vector<std::uint8_t> nal{static_cast<std::uint8_t>((slice.reference ? 0x20U : 0U) | (slice.idr ? 5U : 1U))};
    const auto payload = w.rbsp();
    nal.insert(nal.end(), payload.begin(), payload.end());
    return nal;
}

// An H.265 PPS, ID 0 on SPS 0, up to the default active reference counts and a
// minimal rest.
inline std::vector<std::uint8_t> h265_pps(std::uint32_t list0_minus1 = 0, std::uint32_t list1_minus1 = 0) {
    BitWriter w;
    w.ue(0);   // pps_pic_parameter_set_id
    w.ue(0);   // pps_seq_parameter_set_id
    w.u(7, 0); // dependent segments, output flag, extra header bits, sign hiding, cabac init
    w.ue(list0_minus1);
    w.ue(list1_minus1);
    w.se(0);       // init_qp_minus26
    w.u(3, 0);     // constrained intra, transform skip, cu qp delta
    w.se(0);       // pps_cb_qp_offset
    w.se(0);       // pps_cr_qp_offset
    w.u(10, 0);    // the flags up to lists_modification_present_flag
    w.ue(0);       // log2_parallel_merge_level_minus2
    w.u(2, 0);     // slice header extension, pps extension
    std::vector<std::uint8_t> nal{0x44, 0x01};
    const auto payload = w.rbsp();
    nal.insert(nal.end(), payload.begin(), payload.end());
    return nal;
}

// One st_ref_pic_set() of an H265Sps: explicit (delta POCs, nearest first, as
// DeltaPocS0 and DeltaPocS1), or predicted from the set before it.
struct RefSet {
    std::vector<std::int32_t> negative{};
    std::vector<std::int32_t> positive{};
    bool inter{false};
    std::int32_t delta_rps{};
    // (used_by_curr_pic_flag, use_delta_flag) of each entry of the reference set,
    // then of delta_rps itself.
    std::vector<std::pair<bool, bool>> flags{};
};

struct H265Sps {
    std::uint32_t sub_layers_minus1{0};
    bool temporal_id_nesting{true};
    std::uint32_t profile_space{0};
    std::uint32_t profile_idc{1};
    bool reserved_bit{false}; // a set bit among the reserved ones of profile_tier_level
    // The first 32 of the 44 bits behind the source flags: constraint flags from
    // profile 4 on (RExt, as an x265 Main Intra stream sets), reserved before.
    std::uint32_t reserved_high{0};
    std::uint32_t level_idc{93};
    std::uint32_t sub_layer_reserved{0};
    std::vector<RefSet> ref_sets{}; // replaces the one set of `set_pictures`
    bool ordering_all{true}; // sps_sub_layer_ordering_info_present_flag
    // Per sub-layer (highest last); a missing entry repeats the last.
    std::vector<std::uint32_t> max_dec_pic_buffering_minus1{4};
    std::vector<std::uint32_t> max_num_reorder{2};
    std::uint32_t set_pictures{1}; // in the one short-term reference picture set
    bool long_term{false};
    // scaling_list_data() with every list predicted by this matrix id delta.
    std::optional<std::uint32_t> scaling_matrix_id_delta{};
    bool vui{true};
    bool hrd{false}; // with timing, NAL and VCL, sub-picture parameters
    std::uint32_t cpb_cnt_minus1{0};
    bool restriction{true};
    std::uint32_t min_spatial_segmentation{0};
    bool extension{false}; // sps_extension_present_flag
};

// seq_parameter_set_rbsp() of a 1280x720 Main stream, sps_id 0, vps_id 0.
inline std::vector<std::uint8_t> h265_sps(const H265Sps& sps) {
    BitWriter w;
    w.u(4, 0); // sps_video_parameter_set_id
    w.u(3, sps.sub_layers_minus1);
    w.flag(sps.temporal_id_nesting); // sps_temporal_id_nesting_flag
    // profile_tier_level(1, sub_layers_minus1)
    w.u(2, sps.profile_space);
    w.flag(false); // general_tier_flag
    w.u(5, sps.profile_idc);
    w.u(32, 0x60000000);
    w.u(4, 0x9);
    w.u(32, sps.reserved_high);
    w.u(12, sps.reserved_bit ? 1 : 0);
    w.u(8, sps.level_idc); // general_level_idc
    for (std::uint32_t i = 0; i < sps.sub_layers_minus1; ++i) {
        w.flag(false); // sub_layer_profile_present_flag
        w.flag(false); // sub_layer_level_present_flag
    }
    if (sps.sub_layers_minus1 > 0) {
        for (std::uint32_t i = sps.sub_layers_minus1; i < 8; ++i) {
            w.u(2, sps.sub_layer_reserved);
        }
    }
    w.ue(0);   // sps_seq_parameter_set_id
    w.ue(1);   // chroma_format_idc
    w.ue(1280);
    w.ue(720);
    w.flag(false); // conformance_window_flag
    w.ue(0);       // bit_depth_luma_minus8
    w.ue(0);       // bit_depth_chroma_minus8
    w.ue(4);       // log2_max_pic_order_cnt_lsb_minus4
    w.flag(sps.ordering_all);
    const auto at = [](const std::vector<std::uint32_t>& values, std::uint32_t i) {
        return values.at(std::min<std::size_t>(i, values.size() - 1));
    };
    for (std::uint32_t i = sps.ordering_all ? 0 : sps.sub_layers_minus1; i <= sps.sub_layers_minus1; ++i) {
        w.ue(at(sps.max_dec_pic_buffering_minus1, i));
        w.ue(at(sps.max_num_reorder, i));
        w.ue(0); // sps_max_latency_increase_plus1
    }
    w.ue(0); // log2_min_luma_coding_block_size_minus3
    w.ue(3); // log2_diff_max_min_luma_coding_block_size
    w.ue(0); // log2_min_luma_transform_block_size_minus2
    w.ue(3); // log2_diff_max_min_luma_transform_block_size
    w.ue(0); // max_transform_hierarchy_depth_inter
    w.ue(0); // max_transform_hierarchy_depth_intra
    w.flag(sps.scaling_matrix_id_delta.has_value()); // scaling_list_enabled_flag
    if (sps.scaling_matrix_id_delta) {
        w.flag(true); // sps_scaling_list_data_present_flag
        for (unsigned size = 0; size < 4; ++size) {
            for (unsigned matrix = 0; matrix < 6; matrix += size == 3 ? 3U : 1U) {
                w.flag(false); // scaling_list_pred_mode_flag
                w.ue(matrix == 0 ? 0 : *sps.scaling_matrix_id_delta);
            }
        }
    }
    w.flag(false); // amp_enabled_flag
    w.flag(true);  // sample_adaptive_offset_enabled_flag
    w.flag(false); // pcm_enabled_flag
    if (sps.ref_sets.empty()) {
        w.ue(1);                // num_short_term_ref_pic_sets
        w.ue(sps.set_pictures); // num_negative_pics
        w.ue(0);                // num_positive_pics
        for (std::uint32_t i = 0; i < sps.set_pictures; ++i) {
            w.ue(0);      // delta_poc_s0_minus1
            w.flag(true); // used_by_curr_pic_s0_flag
        }
    } else {
        w.ue(static_cast<std::uint32_t>(sps.ref_sets.size()));
        for (std::size_t index = 0; index < sps.ref_sets.size(); ++index) {
            const RefSet& set = sps.ref_sets[index];
            if (index != 0) {
                w.flag(set.inter); // inter_ref_pic_set_prediction_flag
            }
            if (set.inter) {
                w.flag(set.delta_rps < 0); // delta_rps_sign
                w.ue(static_cast<std::uint32_t>(std::abs(set.delta_rps)) - 1);
                for (const auto& [used, use_delta] : set.flags) {
                    w.flag(used);
                    if (!used) {
                        w.flag(use_delta);
                    }
                }
            } else {
                w.ue(static_cast<std::uint32_t>(set.negative.size()));
                w.ue(static_cast<std::uint32_t>(set.positive.size()));
                std::int32_t before = 0;
                for (const std::int32_t poc : set.negative) {
                    w.ue(static_cast<std::uint32_t>(before - poc - 1)); // delta_poc_s0_minus1
                    w.flag(true);
                    before = poc;
                }
                before = 0;
                for (const std::int32_t poc : set.positive) {
                    w.ue(static_cast<std::uint32_t>(poc - before - 1)); // delta_poc_s1_minus1
                    w.flag(true);
                    before = poc;
                }
            }
        }
    }
    w.flag(sps.long_term);
    if (sps.long_term) {
        w.ue(0); // num_long_term_ref_pics_sps
    }
    w.flag(true);  // sps_temporal_mvp_enabled_flag
    w.flag(true);  // strong_intra_smoothing_enabled_flag
    w.flag(sps.vui); // vui_parameters_present_flag
    if (sps.vui) {
        w.flag(false); // aspect_ratio_info_present_flag
        w.flag(false); // overscan_info_present_flag
        w.flag(true);  // video_signal_type_present_flag
        w.u(3, 5);
        w.flag(false);
        w.flag(true);
        w.u(8, 1);
        w.u(8, 1);
        w.u(8, 1);
        w.flag(false); // chroma_loc_info_present_flag
        w.u(3, 0);     // neutral_chroma_indication, field_seq, frame_field_info_present
        w.flag(false); // default_display_window_flag
        w.flag(sps.hrd); // vui_timing_info_present_flag
        if (sps.hrd) {
            w.u(32, 1);
            w.u(32, 60);
            w.flag(true); // vui_poc_proportional_to_timing_flag
            w.ue(0);
            w.flag(true); // vui_hrd_parameters_present_flag
            w.flag(true); // nal_hrd_parameters_present_flag
            w.flag(true); // vcl_hrd_parameters_present_flag
            w.flag(true); // sub_pic_hrd_params_present_flag
            w.u(19, 0x2a5a5);
            w.u(12, 0); // bit_rate_scale, cpb_size_scale, cpb_size_du_scale
            w.u(15, 0x5aa5);
            for (std::uint32_t layer = 0; layer <= sps.sub_layers_minus1; ++layer) {
                w.flag(false); // fixed_pic_rate_general_flag
                w.flag(false); // fixed_pic_rate_within_cvs_flag
                w.flag(false); // low_delay_hrd_flag
                w.ue(sps.cpb_cnt_minus1);
                for (std::uint32_t i = 0; i < 2 * (std::min<std::uint32_t>(sps.cpb_cnt_minus1, 31) + 1); ++i) {
                    w.ue(1000);
                    w.ue(2000);
                    w.ue(3000);
                    w.ue(4000);
                    w.flag(false); // cbr_flag
                }
            }
        }
        w.flag(sps.restriction); // bitstream_restriction_flag
        if (sps.restriction) {
            w.u(3, 0);
            w.ue(sps.min_spatial_segmentation);
            w.ue(2);
            w.ue(1);
            w.ue(15);
            w.ue(15);
        }
    }
    w.flag(sps.extension); // sps_extension_present_flag
    if (sps.extension) {
        w.u(8, 0x80); // sps_range_extension_flag, the others 0
        w.u(9, 0);    // sps_range_extension()
    }
    std::vector<std::uint8_t> nal{0x42, 0x01};
    const auto payload = w.rbsp();
    nal.insert(nal.end(), payload.begin(), payload.end());
    return nal;
}

// An Annex-B access unit of the given NALs (headers included).
inline std::vector<std::uint8_t> annex_b(std::initializer_list<std::vector<std::uint8_t>> nals) {
    std::vector<std::uint8_t> au;
    for (const auto& nal : nals) {
        au.insert(au.end(), {0, 0, 0, 1});
        au.insert(au.end(), nal.begin(), nal.end());
    }
    return au;
}

} // namespace aa::consumer::gpu::test
