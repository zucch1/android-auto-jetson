// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/consumer/DecodeTelemetry.hpp>
#include <aa/consumer/UploadFrame.hpp>
#include <aa/core/Result.hpp>
#include <gst/video/video.h>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace aa::consumer {

struct UploadColour final {
    GstVideoColorimetry colour{};
    GstVideoChromaSite chroma{GST_VIDEO_CHROMA_SITE_UNKNOWN};

    bool operator==(const UploadColour& other) const {
        return gst_video_colorimetry_is_equal(&colour, &other.colour) && chroma == other.chroma;
    }

    [[nodiscard]] std::string describe() const {
        const std::unique_ptr<gchar, decltype(&g_free)> text{
            gst_video_colorimetry_to_string(&colour), g_free};
        return std::string{text ? text.get() : "unspecified"} + ", chroma-site=" +
            std::to_string(chroma);
    }
};

inline std::optional<std::string> upload_bit_depth_error(const GstStructure* caps) {
    for (const char* field : {"bit-depth-luma", "bit-depth-chroma", "bit-depth"}) {
        const GValue* value = gst_structure_get_value(caps, field);
        if (value && G_VALUE_HOLDS_INT(value) && g_value_get_int(value) > 8) {
            return std::string{field} + "=" + std::to_string(g_value_get_int(value));
        }
        if (value && G_VALUE_HOLDS_UINT(value) && g_value_get_uint(value) > 8) {
            return std::string{field} + "=" + std::to_string(g_value_get_uint(value));
        }
    }
    if (const auto* format = gst_structure_get_string(caps, "format")) {
        const auto pixel_format = gst_video_format_from_string(format);
        if (pixel_format == GST_VIDEO_FORMAT_UNKNOWN) { return "format=" + std::string{format}; }
        const auto* info = gst_video_format_get_info(pixel_format);
        if (!info || GST_VIDEO_FORMAT_INFO_N_COMPONENTS(info) < 3) { return "format=" + std::string{format}; }
        for (unsigned i = 0; i < 3; ++i) {
            if (GST_VIDEO_FORMAT_INFO_DEPTH(info, i) != 8) { return "format=" + std::string{format}; }
        }
    }
    return {};
}

inline std::optional<std::string> unsupported_upload_colour(const UploadColour& value) {
    const auto& colour = value.colour;
    switch (colour.matrix) {
    case GST_VIDEO_COLOR_MATRIX_UNKNOWN:
    case GST_VIDEO_COLOR_MATRIX_BT601:
    case GST_VIDEO_COLOR_MATRIX_BT709: break;
    default: return "matrix=" + std::to_string(colour.matrix);
    }
    switch (colour.transfer) {
    case GST_VIDEO_TRANSFER_UNKNOWN:
    case GST_VIDEO_TRANSFER_BT601:
    case GST_VIDEO_TRANSFER_BT709:
    case GST_VIDEO_TRANSFER_SMPTE240M:
    case GST_VIDEO_TRANSFER_SRGB: break;
    default: return "transfer=" + std::to_string(colour.transfer);
    }
    switch (colour.primaries) {
    case GST_VIDEO_COLOR_PRIMARIES_UNKNOWN:
    case GST_VIDEO_COLOR_PRIMARIES_BT709:
    case GST_VIDEO_COLOR_PRIMARIES_BT470BG:
    case GST_VIDEO_COLOR_PRIMARIES_SMPTE170M:
    case GST_VIDEO_COLOR_PRIMARIES_SMPTE240M: break;
    default: return "primaries=" + std::to_string(colour.primaries);
    }
    switch (colour.range) {
    case GST_VIDEO_COLOR_RANGE_UNKNOWN:
    case GST_VIDEO_COLOR_RANGE_16_235:
    case GST_VIDEO_COLOR_RANGE_0_255: break;
    default: return "range=" + std::to_string(colour.range);
    }
    switch (value.chroma) {
    case GST_VIDEO_CHROMA_SITE_UNKNOWN:
    case GST_VIDEO_CHROMA_SITE_JPEG:
    case GST_VIDEO_CHROMA_SITE_MPEG2:
    case GST_VIDEO_CHROMA_SITE_COSITED: break;
    default: return "chroma-site=" + std::to_string(value.chroma);
    }
    return {};
}

inline core::Result<UploadColour> upload_colour(const GstStructure* caps, std::string& detail) {
    UploadColour result;
    if (const auto* value = gst_structure_get_string(caps, "colorimetry")) {
        if (!gst_video_colorimetry_from_string(&result.colour, value)) {
            detail = "invalid colorimetry=" + std::string{value};
            return Error{ErrorCode::colour_unsupported};
        }
    }
    if (const auto* value = gst_structure_get_string(caps, "chroma-site")) {
        const std::string_view site{value};
        if (site == "jpeg") { result.chroma = GST_VIDEO_CHROMA_SITE_JPEG; }
        else if (site == "mpeg2") { result.chroma = GST_VIDEO_CHROMA_SITE_MPEG2; }
        else if (site == "cosited") { result.chroma = GST_VIDEO_CHROMA_SITE_COSITED; }
        else if (site == "dv") { result.chroma = GST_VIDEO_CHROMA_SITE_DV; }
        else if (site != "unknown") {
            detail = "invalid chroma-site=" + std::string{value};
            return Error{ErrorCode::colour_unsupported};
        }
    }
    return result;
}

inline core::Result<UploadColour> resolve_upload_colour(
    const UploadColour& sps, const UploadColour& parser, const UploadColour& decoder,
    bool nvdec, bool nvvidconv, std::optional<DecodeColourDisagreement>& diagnostic, std::string& detail) {
    UploadColour stream;
    UploadColour result;
    bool disagrees = false;
    // NVDEC fills absent VUI fields with its BT.601 tuple. The range can
    // still be full (1:4:16:4), while the matrix is a decoder default.
    auto default_tuple = decoder.colour;
    default_tuple.range = GST_VIDEO_COLOR_RANGE_16_235;
    const bool nvdec_bt601 = nvdec && gst_video_colorimetry_matches(&default_tuple, "bt601");
    const auto pick = [&disagrees](auto sps_value, auto parser_value, auto decoder_value,
                                  auto& stream_value, bool decoder_default = false) {
        using Field = decltype(sps_value);
        stream_value = sps_value != Field{} ? sps_value : parser_value;
        if (stream_value != Field{}) {
            disagrees |= decoder_value != Field{} && decoder_value != stream_value;
            return stream_value;
        }
        return decoder_default ? Field{} : decoder_value;
    };
    result.colour.matrix = pick(sps.colour.matrix, parser.colour.matrix, decoder.colour.matrix,
                                stream.colour.matrix, nvdec_bt601);
    result.colour.range = pick(sps.colour.range, parser.colour.range, decoder.colour.range,
                               stream.colour.range, nvdec_bt601 &&
                               decoder.colour.range == GST_VIDEO_COLOR_RANGE_16_235);
    result.colour.transfer = pick(sps.colour.transfer, parser.colour.transfer, decoder.colour.transfer,
                                  stream.colour.transfer);
    result.colour.primaries = pick(sps.colour.primaries, parser.colour.primaries, decoder.colour.primaries,
                                   stream.colour.primaries);
    result.chroma = pick(sps.chroma, parser.chroma, decoder.chroma, stream.chroma);

    if (auto field = unsupported_upload_colour(stream)) {
        detail = "parser caps: " + *field + " (" + stream.describe() + ")";
        return Error{ErrorCode::colour_unsupported};
    }
    if (auto field = unsupported_upload_colour(result)) {
        detail = "decoder caps: " + *field + " (" + decoder.describe() + ")";
        return Error{ErrorCode::colour_unsupported};
    }
    if (disagrees && !diagnostic) {
        diagnostic = DecodeColourDisagreement{decoder.describe(), stream.describe()};
    }
    // nvvidconv converts NVMM output to system-memory I420 in limited-range
    // BT.601 (NVBUF_COLOR_FORMAT_YUV420) while carrying upstream colorimetry
    // through its caps, so output caps cannot be trusted to describe the
    // pixels. Streams with no matrix and non-full range pass through unchanged
    // because nvv4l2decoder defaults them to NVBUF_COLOR_FORMAT_NV12. (#474)
    if (nvvidconv &&
        !(result.colour.matrix == GST_VIDEO_COLOR_MATRIX_UNKNOWN &&
          result.colour.range != GST_VIDEO_COLOR_RANGE_0_255)) {
        result.colour.matrix = GST_VIDEO_COLOR_MATRIX_BT601;
        result.colour.range = GST_VIDEO_COLOR_RANGE_16_235;
    }
    return result;
}

} // namespace aa::consumer
