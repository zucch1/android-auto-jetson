// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/consumer/UploadFrame.hpp>
#include <aa/core/Result.hpp>
#include <gst/video/video.h>
#include <optional>
#include <string_view>

namespace aa::consumer {

struct UploadColour final {
    YuvMatrix matrix{};
    YuvRange range{};
    bool cosited_x{};
    bool cosited_y{};
    bool chroma_specified{};
    bool operator==(const UploadColour&) const = default;

    [[nodiscard]] UploadColour with_fallback(const UploadColour& fallback) const {
        UploadColour result = *this;
        if (matrix == YuvMatrix::unspecified) { result.matrix = fallback.matrix; }
        if (range == YuvRange::unspecified) { result.range = fallback.range; }
        if (!chroma_specified) {
            result.cosited_x = fallback.cosited_x;
            result.cosited_y = fallback.cosited_y;
            result.chroma_specified = fallback.chroma_specified;
        }
        return result;
    }
};

inline bool upload_bit_depth_supported(const GstStructure* caps) {
    for (const char* field : {"bit-depth-luma", "bit-depth-chroma", "bit-depth"}) {
        const GValue* value = gst_structure_get_value(caps, field);
        if ((value && G_VALUE_HOLDS_INT(value) && g_value_get_int(value) > 8) ||
            (value && G_VALUE_HOLDS_UINT(value) && g_value_get_uint(value) > 8)) {
            return false;
        }
    }
    if (const auto* format = gst_structure_get_string(caps, "format")) {
        const auto pixel_format = gst_video_format_from_string(format);
        if (pixel_format == GST_VIDEO_FORMAT_UNKNOWN) { return false; }
        const auto* info = gst_video_format_get_info(pixel_format);
        if (!info || GST_VIDEO_FORMAT_INFO_N_COMPONENTS(info) < 3) { return false; }
        for (unsigned i = 0; i < 3; ++i) {
            if (GST_VIDEO_FORMAT_INFO_DEPTH(info, i) != 8) { return false; }
        }
    }
    return true;
}

inline std::optional<Error> apply_colour_description(UploadColour& result,
                                                      const GstVideoColorimetry& colour) {
    switch (colour.matrix) {
    case GST_VIDEO_COLOR_MATRIX_UNKNOWN: break;
    case GST_VIDEO_COLOR_MATRIX_BT601: result.matrix = YuvMatrix::bt601; break;
    case GST_VIDEO_COLOR_MATRIX_BT709: result.matrix = YuvMatrix::bt709; break;
    default: return Error{ErrorCode::colour_unsupported};
    }
    switch (colour.transfer) {
    case GST_VIDEO_TRANSFER_UNKNOWN:
    case GST_VIDEO_TRANSFER_BT601:
    case GST_VIDEO_TRANSFER_BT709:
    case GST_VIDEO_TRANSFER_SMPTE240M:
    case GST_VIDEO_TRANSFER_SRGB: break;
    default: return Error{ErrorCode::colour_unsupported};
    }
    switch (colour.primaries) {
    case GST_VIDEO_COLOR_PRIMARIES_UNKNOWN:
    case GST_VIDEO_COLOR_PRIMARIES_BT709:
    case GST_VIDEO_COLOR_PRIMARIES_BT470BG:
    case GST_VIDEO_COLOR_PRIMARIES_SMPTE170M:
    case GST_VIDEO_COLOR_PRIMARIES_SMPTE240M: break;
    default: return Error{ErrorCode::colour_unsupported};
    }
    return {};
}

inline core::Result<UploadColour> upload_colour(const GstStructure* caps) {
    UploadColour result;
    if (const auto* value = gst_structure_get_string(caps, "colorimetry")) {
        GstVideoColorimetry colour{};
        if (!gst_video_colorimetry_from_string(&colour, value)) {
            return Error{ErrorCode::colour_unsupported};
        }
        if (const auto error = apply_colour_description(result, colour)) { return *error; }
        switch (colour.range) {
        case GST_VIDEO_COLOR_RANGE_UNKNOWN: break;
        case GST_VIDEO_COLOR_RANGE_16_235: result.range = YuvRange::limited; break;
        case GST_VIDEO_COLOR_RANGE_0_255: result.range = YuvRange::full; break;
        default: return Error{ErrorCode::colour_unsupported};
        }
    }
    if (const auto* value = gst_structure_get_string(caps, "chroma-site")) {
        const std::string_view site{value};
        result.chroma_specified = site != "unknown";
        if (site == "mpeg2" || site == "cosited") { result.cosited_x = true; }
        if (site == "cosited") { result.cosited_y = true; }
        if (site != "jpeg" && site != "mpeg2" && site != "cosited" && site != "unknown") {
            return Error{ErrorCode::colour_unsupported};
        }
    }
    return result;
}

} // namespace aa::consumer
