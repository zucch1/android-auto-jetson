// SPDX-License-Identifier: GPL-3.0-or-later
// Builds H.264 and H.265 sequence parameter sets (NAL header included, with
// emulation prevention) from chosen fields, after the ITU-T syntax tables, for
// the parser tests and the reorder gate (docs/gpu-video.md §8 "Decoder input
// mode"). A TEST helper: only the fields the tests vary are parameters.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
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
    std::uint32_t poc_type{0};
    std::uint32_t width_mbs{80};  // 1280
    std::uint32_t height_mbs{45}; // 720
    bool vui{true};
    bool timing{true};
    bool nal_hrd{false};
    bool vcl_hrd{false};
    std::uint32_t cpb_cnt_minus1{0};
    bool restriction{true};
    std::uint32_t max_num_reorder{2};
    std::uint32_t max_dec_frame_buffering{4};
};

// seq_parameter_set_rbsp() with sps_id 0, BT.709 limited colour.
inline std::vector<std::uint8_t> h264_sps(const H264Sps& sps) {
    BitWriter w;
    w.u(8, sps.profile_idc);
    w.u(8, 0); // constraint flags, reserved
    w.u(8, 31);
    w.ue(0); // seq_parameter_set_id
    if (sps.profile_idc == 100) {
        w.ue(1);       // chroma_format_idc
        w.ue(0);       // bit_depth_luma_minus8
        w.ue(0);       // bit_depth_chroma_minus8
        w.flag(false); // qpprime_y_zero_transform_bypass_flag
        w.flag(false); // seq_scaling_matrix_present_flag
    }
    w.ue(0); // log2_max_frame_num_minus4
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
    w.ue(4);       // max_num_ref_frames
    w.flag(false); // gaps_in_frame_num_value_allowed_flag
    w.ue(sps.width_mbs - 1);
    w.ue(sps.height_mbs - 1);
    w.flag(true);  // frame_mbs_only_flag
    w.flag(true);  // direct_8x8_inference_flag
    w.flag(false); // frame_cropping_flag
    w.flag(sps.vui);
    if (sps.vui) {
        w.flag(false); // aspect_ratio_info_present_flag
        w.flag(false); // overscan_info_present_flag
        w.flag(true);  // video_signal_type_present_flag
        w.u(3, 5);
        w.flag(false); // video_full_range_flag
        w.flag(true);  // colour_description_present_flag
        w.u(8, 1);
        w.u(8, 1);
        w.u(8, 1);
        w.flag(false); // chroma_loc_info_present_flag
        w.flag(sps.timing);
        if (sps.timing) {
            w.u(32, 1);
            w.u(32, 60);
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
            w.ue(16);
            w.ue(16);
            w.ue(sps.max_num_reorder);
            w.ue(sps.max_dec_frame_buffering);
        }
    }
    std::vector<std::uint8_t> nal{0x67};
    const auto payload = w.rbsp();
    nal.insert(nal.end(), payload.begin(), payload.end());
    return nal;
}

struct H265Sps {
    std::uint32_t sub_layers_minus1{0};
    bool ordering_all{true}; // sps_sub_layer_ordering_info_present_flag
    // Per sub-layer (highest last); a missing entry repeats the last.
    std::vector<std::uint32_t> max_dec_pic_buffering_minus1{4};
    std::vector<std::uint32_t> max_num_reorder{2};
};

// seq_parameter_set_rbsp() of a 1280x720 Main stream, sps_id 0, vps_id 0.
inline std::vector<std::uint8_t> h265_sps(const H265Sps& sps) {
    BitWriter w;
    w.u(4, 0); // sps_video_parameter_set_id
    w.u(3, sps.sub_layers_minus1);
    w.flag(true); // sps_temporal_id_nesting_flag
    // profile_tier_level(1, sub_layers_minus1)
    w.u(3, 0);
    w.u(5, 1); // general_profile_idc: Main
    w.u(32, 0x60000000);
    w.u(4, 0x9);
    w.u(32, 0);
    w.u(12, 0);
    w.u(8, 93); // general_level_idc
    for (std::uint32_t i = 0; i < sps.sub_layers_minus1; ++i) {
        w.flag(false); // sub_layer_profile_present_flag
        w.flag(false); // sub_layer_level_present_flag
    }
    if (sps.sub_layers_minus1 > 0) {
        for (std::uint32_t i = sps.sub_layers_minus1; i < 8; ++i) {
            w.u(2, 0);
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
    w.flag(false); // scaling_list_enabled_flag
    w.flag(false); // amp_enabled_flag
    w.flag(true);  // sample_adaptive_offset_enabled_flag
    w.flag(false); // pcm_enabled_flag
    w.ue(1);       // num_short_term_ref_pic_sets
    w.ue(1);       // num_negative_pics
    w.ue(0);       // num_positive_pics
    w.ue(0);       // delta_poc_s0_minus1
    w.flag(true);  // used_by_curr_pic_s0_flag
    w.flag(false); // long_term_ref_pics_present_flag
    w.flag(true);  // sps_temporal_mvp_enabled_flag
    w.flag(true);  // strong_intra_smoothing_enabled_flag
    w.flag(true);  // vui_parameters_present_flag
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
    // The rest of the VUI is not read by the parser.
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
