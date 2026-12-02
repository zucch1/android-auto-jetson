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

inline core::Result<UploadColour> sps_colour(std::span<const std::uint8_t> ebsp) {
    // Only SPS NALs reach here. Bound the scratch copy independently of AU size.
    if (ebsp.size() > 64 * 1024) { return Error{ErrorCode::codec_unsupported}; }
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
        if (chroma_format > 3) { return Error{ErrorCode::codec_unsupported}; }
        if (chroma_format == 3) { bits.read(); }
        const auto luma_depth = bits.ue();
        const auto chroma_depth = bits.ue();
        if (luma_depth != 0 || chroma_depth != 0) { return Error{ErrorCode::codec_unsupported}; }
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
        if (cycle > 255) { return Error{ErrorCode::codec_unsupported}; }
        for (unsigned i = 0; i < cycle; ++i) { bits.se(); }
    } else if (order != 2) {
        return Error{ErrorCode::codec_unsupported};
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
            colour.range = bits.read() ? YuvRange::full : YuvRange::limited;
            if (bits.read()) {
                const auto primaries = bits.read(8);
                const auto transfer = bits.read(8);
                const auto matrix = bits.read(8);
                if (!bits.good()) { return Error{ErrorCode::codec_unsupported}; }
                GstVideoColorimetry description{};
                description.primaries = gst_video_color_primaries_from_iso(primaries);
                description.transfer = gst_video_transfer_function_from_iso(transfer);
                description.matrix = gst_video_color_matrix_from_iso(matrix);
                // GStreamer maps reserved values and ISO's unspecified (2)
                // to UNKNOWN. Only unspecified can use the SDR fallback.
                if ((description.primaries == GST_VIDEO_COLOR_PRIMARIES_UNKNOWN && primaries != 2) ||
                    (description.transfer == GST_VIDEO_TRANSFER_UNKNOWN && transfer != 2) ||
                    (description.matrix == GST_VIDEO_COLOR_MATRIX_UNKNOWN && matrix != 2)) {
                    return Error{ErrorCode::colour_unsupported};
                }
                if (const auto error = apply_colour_description(colour, description)) { return *error; }
            }
        }
        if (bits.read()) { // chroma_loc_info_present_flag
            const auto top = bits.ue();
            const auto bottom = bits.ue();
            if (top != bottom || top > 2) { return Error{ErrorCode::colour_unsupported}; }
            colour.cosited_x = top != 1; // 0: left, 1: center, 2: top-left
            colour.cosited_y = top == 2;
            colour.chroma_specified = true;
        }
    }
    if (!bits.good()) { return Error{ErrorCode::codec_unsupported}; }
    return colour;
}

inline core::Result<std::optional<UploadColour>> annex_b_colour(std::span<const std::uint8_t> au) {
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
            const auto parsed = sps_colour(std::span(nal + 1, end));
            if (!parsed) { return parsed.error(); }
            if (colour && *colour != parsed.value()) { return Error{ErrorCode::colour_unsupported}; }
            colour = parsed.value();
        }
        start = end;
    }
    return colour;
}

} // namespace upload_h264
} // namespace aa::consumer
