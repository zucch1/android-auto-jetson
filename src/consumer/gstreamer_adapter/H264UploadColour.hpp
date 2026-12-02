// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "UploadCaps.hpp"

#include <gst/base/gstbitreader.h>
#include <algorithm>
#include <array>
#include <cstdint>
#include <span>
#include <vector>

namespace aa::consumer {
namespace upload_h264 {

// SPS fields are read only through the colour and chroma-location VUI fields.
class SpsBits {
public:
    explicit SpsBits(std::span<const std::uint8_t> bytes) {
        gst_bit_reader_init(&reader_, bytes.data(), static_cast<guint>(bytes.size()));
    }

    unsigned read(unsigned width = 1) {
        guint32 value{};
        good_ = good_ && gst_bit_reader_get_bits_uint32(&reader_, &value, width);
        return value;
    }

    unsigned ue() {
        unsigned zeros = 0;
        while (good_ && !read()) {
            if (++zeros == 32) { good_ = false; }
        }
        return good_ && zeros ? (1U << zeros) - 1U + read(zeros) : 0U;
    }

    int se() {
        const auto code = ue();
        return code % 2 ? static_cast<int>(code / 2) + 1 : -static_cast<int>(code / 2);
    }

    [[nodiscard]] bool good() const { return good_; }

private:
    GstBitReader reader_;
    bool good_{true};
};

inline core::Result<UploadColour> sps_colour(std::span<const std::uint8_t> ebsp, std::string& detail) {
    const auto codec_error = [&detail](std::string reason) {
        detail = "H.264 SPS: " + reason;
        return Error{ErrorCode::codec_unsupported};
    };
    const auto colour_error = [&detail](std::string reason) {
        detail = "H.264 SPS VUI: " + reason;
        return Error{ErrorCode::colour_unsupported};
    };
    // Only SPS NALs reach here. Bound the scratch copy independently of AU size.
    if (ebsp.size() > 64 * 1024) { return codec_error("size=" + std::to_string(ebsp.size())); }
    std::vector<std::uint8_t> rbsp;
    rbsp.reserve(ebsp.size());
    unsigned zeros = 0;
    for (auto byte : ebsp) {
        if (zeros == 2 && byte == 3) {
            zeros = 0;
            continue;
        }
        rbsp.push_back(byte);
        zeros = byte == 0 ? zeros + 1 : 0;
    }

    SpsBits bits(rbsp);
    const auto profile = bits.read(8);
    bits.read(16); // constraints, level
    bits.ue();     // SPS ID
    switch (profile) {
    case 44: case 83: case 86: case 100: case 110: case 118: case 122:
    case 128: case 134: case 135: case 138: case 139: case 144: case 244: {
        const auto chroma_format = bits.ue();
        if (chroma_format > 3) { return codec_error("chroma_format_idc=" + std::to_string(chroma_format)); }
        if (chroma_format == 3) { bits.read(); }
        const auto luma_depth = bits.ue();
        const auto chroma_depth = bits.ue();
        if (luma_depth != 0 || chroma_depth != 0) {
            return codec_error("bit_depth_luma_minus8=" + std::to_string(luma_depth) +
                               ", bit_depth_chroma_minus8=" + std::to_string(chroma_depth));
        }
        bits.read(); // transform bypass
        if (bits.read()) {
            for (unsigned list = 0; list < (chroma_format == 3 ? 12U : 8U); ++list) {
                if (!bits.read()) { continue; }
                int next = 8;
                int last = 8;
                for (unsigned i = 0; i < (list < 6 ? 16U : 64U) && next; ++i) {
                    next = (last + bits.se() % 256 + 256) % 256;
                    if (next) { last = next; }
                }
            }
        }
        break;
    }
    default: break;
    }
    bits.ue(); // log2_max_frame_num_minus4
    const auto order = bits.ue();
    if (order == 0) {
        bits.ue();
    } else if (order == 1) {
        bits.read();
        bits.se();
        bits.se();
        const auto cycle = bits.ue();
        if (cycle > 255) {
            return codec_error("num_ref_frames_in_pic_order_cnt_cycle=" + std::to_string(cycle));
        }
        for (unsigned i = 0; i < cycle; ++i) { bits.se(); }
    } else if (order != 2) {
        return codec_error("pic_order_cnt_type=" + std::to_string(order));
    }
    bits.ue(); // max_num_ref_frames
    bits.read();
    bits.ue(); // width in macroblocks
    bits.ue(); // height in map units
    if (!bits.read()) { bits.read(); } // frame_mbs_only_flag, mb_adaptive_frame_field_flag
    bits.read(); // direct_8x8_inference_flag
    if (bits.read()) {
        for (unsigned i = 0; i < 4; ++i) { bits.ue(); }
    }
    UploadColour colour;
    if (bits.read()) { // vui_parameters_present_flag
        if (bits.read() && bits.read(8) == 255) { bits.read(32); }
        if (bits.read()) { bits.read(); }
        if (bits.read()) { // video_signal_type_present_flag
            bits.read(3);
            colour.colour.range = bits.read() ? GST_VIDEO_COLOR_RANGE_0_255 : GST_VIDEO_COLOR_RANGE_16_235;
            if (bits.read()) {
                const auto primaries = bits.read(8);
                const auto transfer = bits.read(8);
                const auto matrix = bits.read(8);
                if (!bits.good()) { return codec_error("truncated SPS"); }
                auto& description = colour.colour;
                description.primaries = gst_video_color_primaries_from_iso(primaries);
                description.transfer = gst_video_transfer_function_from_iso(transfer);
                description.matrix = gst_video_color_matrix_from_iso(matrix);
                // GStreamer maps reserved values and ISO's unspecified (2)
                // to UNKNOWN. Only unspecified can use the SDR fallback.
                if ((description.primaries == GST_VIDEO_COLOR_PRIMARIES_UNKNOWN && primaries != 2) ||
                    (description.transfer == GST_VIDEO_TRANSFER_UNKNOWN && transfer != 2) ||
                    (description.matrix == GST_VIDEO_COLOR_MATRIX_UNKNOWN && matrix != 2)) {
                    return colour_error("colour_primaries=" + std::to_string(primaries) +
                                        ", transfer_characteristics=" + std::to_string(transfer) +
                                        ", matrix_coefficients=" + std::to_string(matrix));
                }
                if (const auto field = unsupported_upload_colour(colour)) {
                    return colour_error(*field + " (" + colour.describe() + ")");
                }
            }
        }
        if (bits.read()) { // chroma_loc_info_present_flag
            const auto top = bits.ue();
            const auto bottom = bits.ue();
            if (top != bottom || top > 2) {
                return colour_error("chroma_sample_loc_type_top_field=" + std::to_string(top) +
                                    ", chroma_sample_loc_type_bottom_field=" + std::to_string(bottom));
            }
            constexpr std::array sites{GST_VIDEO_CHROMA_SITE_MPEG2, GST_VIDEO_CHROMA_SITE_JPEG,
                                       GST_VIDEO_CHROMA_SITE_COSITED};
            colour.chroma = sites[top];
        }
    }
    if (!bits.good()) { return codec_error("truncated SPS"); }
    return colour;
}

inline core::Result<std::optional<UploadColour>> annex_b_colour(
    std::span<const std::uint8_t> au, std::string& detail) {
    constexpr std::array<std::uint8_t, 3> prefix{0, 0, 1};
    std::optional<UploadColour> colour;
    auto start = std::search(au.begin(), au.end(), prefix.begin(), prefix.end());
    while (start != au.end()) {
        const auto nal = start + 3;
        if (nal == au.end()) { break; }
        // Search from the header byte: an empty NAL ("00 00 01" directly
        // after a start code) must not hide the NAL that follows it.
        auto end = std::search(nal, au.end(), prefix.begin(), prefix.end());
        if ((*nal & 31U) == 7U) {
            const auto parsed = sps_colour(std::span(nal + 1, end), detail);
            if (!parsed) { return parsed.error(); }
            if (colour && *colour != parsed.value()) {
                detail = "H.264 SPS VUI: multiple colour descriptions in one access unit (" +
                    colour->describe() + " -> " + parsed.value().describe() + ")";
                return Error{ErrorCode::colour_unsupported};
            }
            colour = parsed.value();
        }
        start = end;
    }
    return colour;
}

} // namespace upload_h264
} // namespace aa::consumer
