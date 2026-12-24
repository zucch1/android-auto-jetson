// SPDX-License-Identifier: GPL-3.0-or-later
// Task 23 consumer decode helper qualification: happy fixture decode with
// frame callbacks and monotonic A/V timestamp carry-through, typed failure on
// unsupported caps, NVIDIA backend honesty (runtime detection, recorded
// disable cause), aa-decode-probe discovery agreement, and the session
// admission contracts (feed-backlog math + timestamp high-water mark).
//
// Task-9 reduced scope (owner-signed 2026-10-06): the decode p95 latency
// budget (<=33 ms at 1280x720@30) and the software H.264 fallback
// qualification are WITHDRAWN claims. This suite records measured budgets and
// asserts NONE of them; the asserted contract is frame delivery, metadata
// carry-through and zero drops on valid fixtures.
#include <aa/consumer/Decode.hpp>
#include <aa/consumer/gpu/Bitstream.hpp>

#include "DecodeSessionState.hpp" // GStreamer-free admission + timestamp state
#include "DecodeTestAccess.hpp"   // internal clock injection for pump integration
#include "UploadCaps.hpp"
#include "H264UploadColour.hpp"
#include "DecodeArrivalProbe.hpp"
#include "../../tools/dummy-display/decode_loss.hpp"
#include "discovery.hpp"          // tools/aa-decode-probe: runtime detection oracle

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <latch>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <sys/wait.h>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <gst/app/gstappsink.h>
#include <gst/app/gstappsrc.h>

namespace {
using namespace aa::consumer;
using aa::core::Milliseconds;
using aa::ErrorCode;
using aa::ipc::VideoAccessUnit;
using aa::protocol::VideoProfile;

constexpr VideoProfile kPrimaryCaps{1280, 720, 30};
constexpr VideoProfile kFallbackCaps{800, 480, 30};
constexpr std::uint64_t kTimestampBaseNs = 5'000'000'000ULL;
constexpr std::uint64_t kFramePeriodNs = 33'333'333ULL;

std::string fixture_path() {
    return std::string{AA_CONSUMER_DECODE_FIXTURE};
}

std::vector<std::uint8_t> read_file(const std::string& path) {
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    if (!input.is_open()) {
        return {};
    }
    const auto size = input.tellg();
    if (size <= 0) {
        return {};
    }
    input.seekg(0);
    std::vector<std::uint8_t> data(static_cast<std::size_t>(size));
    if (!input.read(reinterpret_cast<char*>(data.data()), size)) {
        return {};
    }
    return data;
}

struct AnnexBUnit final {
    std::vector<std::uint8_t> data{};
    bool idr{false};
};

// Access-unit split with the exact acceptance rules of tools/aa-decode-probe
// (src/pipeline.cpp parse_annexb_units): AUD-delimited Baseline (profile_idc
// 66) access units, multi-slice frames kept together. The probe is the
// authority for this grammar; this copy exists so the fixture feeding here
// matches what aa-decode-probe feeds.
std::vector<AnnexBUnit> parse_annexb_units(const std::vector<std::uint8_t>& stream) {
    std::vector<AnnexBUnit> units;
    std::vector<std::size_t> starts;

    for (std::size_t i = 0; i + 3 < stream.size(); ++i) {
        if (stream[i] == 0 && stream[i + 1] == 0) {
            if (stream[i + 2] == 1) {
                starts.push_back(i);
                i += 2;
            } else if (stream[i + 2] == 0 && i + 3 < stream.size() && stream[i + 3] == 1) {
                starts.push_back(i);
                i += 3;
            }
        }
    }
    if (starts.empty()) {
        return units;
    }

    std::vector<std::uint8_t> current;
    bool current_has_idr = false;
    bool au_has_slice = false;
    bool has_aud = false;

    for (std::size_t idx = 0; idx < starts.size(); ++idx) {
        const std::size_t start = starts[idx];
        const std::size_t end = (idx + 1 < starts.size()) ? starts[idx + 1] : stream.size();

        const std::size_t nal_offset = start + (stream[start + 2] == 1 ? 3 : 4);
        if (nal_offset >= stream.size()) {
            continue;
        }
        const std::uint8_t nal_type = static_cast<std::uint8_t>(stream[nal_offset] & 0x1F);
        if (nal_type == 7 && (nal_offset + 1 >= end || stream[nal_offset + 1] != 66)) {
            return {};
        }
        if (nal_type == 9) {
            has_aud = true;
        }
        if ((nal_type == 1 || nal_type == 5) && !has_aud) {
            return {};
        }

        if (nal_type == 9 || ((nal_type == 7 || nal_type == 8) && au_has_slice)) {
            if (au_has_slice) {
                units.push_back({std::move(current), current_has_idr});
                current.clear();
                current_has_idr = false;
                au_has_slice = false;
            }
        }

        current.insert(current.end(), stream.begin() + static_cast<std::ptrdiff_t>(start),
                       stream.begin() + static_cast<std::ptrdiff_t>(end));
        if (nal_type == 5) {
            current_has_idr = true;
            au_has_slice = true;
        } else if (nal_type == 1) {
            au_has_slice = true;
        }
    }
    if (au_has_slice) {
        units.push_back({std::move(current), current_has_idr});
    }
    return units;
}

double percentile_ms(std::vector<double> sorted, double fraction) {
    if (sorted.empty()) {
        return 0.0;
    }
    std::sort(sorted.begin(), sorted.end());
    const auto index = static_cast<std::size_t>(fraction * static_cast<double>(sorted.size() - 1));
    return sorted[index];
}

// Machine-readable measured-budget record (schema aa-consumer-decode-report-1,
// same evidence pattern as the task-22 video bench report). Budgets are
// RECORDED, never asserted: the decode p95 latency budget and the software
// fallback qualification are withdrawn claims (task-9 owner signoff).
const char* report_path() {
    const char* from_env = std::getenv("AA_CONSUMER_DECODE_REPORT");
    return (from_env != nullptr && from_env[0] != '\0') ? from_env : "consumer_decode_report.json";
}

struct FixtureReport final {
    std::string selected_element;
    bool is_hardware{false};
    std::string nvidia_cause;
    std::string negotiated_caps;
    std::uint64_t frames_fed{};
    std::uint64_t frames_delivered{};
    std::uint64_t frames_unmatched{};
    std::uint64_t bytes_fed{};
    double duration_s{};
    double throughput_mbps{};
    double observed_fps{};
    std::size_t latency_samples{};
    double latency_avg_ms{};
    double latency_max_ms{};
    double latency_p95_ms{};

    struct SoftwareSection final {
        bool demonstrated{false};
        std::string selected_element;
        std::uint64_t frames_delivered{};
        std::uint64_t frames_unmatched{};
        bool metadata_identity{false};
        bool monotonic_timestamps{false};
        std::string i420_geometry;
    } software;
};

void write_fixture_report(const FixtureReport& report) {
    std::FILE* out = std::fopen(report_path(), "w");
    if (out == nullptr) {
        return;
    }
    std::fprintf(out,
                 "{\n"
                 "  \"schema\": \"aa-consumer-decode-report-1\",\n"
                 "  \"qualification\": \"consumer-side decode helper (task 23) happy fixture "
                 "decode at reduced scope; measured budgets recorded, never asserted\",\n"
                 "  \"reduced_scope_boundary\": {\n"
                 "    \"source\": \"task-9 owner signoff 2026-10-06 "
                 "(.omo/evidence/jetson-android-auto-receiver/task-9-owner-signoff.json)\",\n"
                 "    \"withdrawn_claims\": [\n"
                 "      \"decode p95 latency at most 33 ms at 1280x720@30\",\n"
                 "      \"software H.264 fallback path qualification\"\n"
                 "    ],\n"
                 "    \"budgets_asserted\": false\n"
                 "  },\n"
                 "  \"decoder\": \"%s\",\n"
                 "  \"is_hardware\": %s,\n"
                 "  \"nvidia_cause\": \"%s\",\n"
                 "  \"negotiated_caps\": \"%s\",\n"
                 "  \"frames_fed\": %llu,\n"
                 "  \"frames_delivered\": %llu,\n"
                 "  \"frames_unmatched\": %llu,\n"
                 "  \"drops\": %llu,\n"
                 "  \"bytes_fed\": %llu,\n"
                 "  \"duration_s\": %.6f,\n"
                 "  \"throughput_mbps\": %.3f,\n"
                 "  \"observed_fps\": %.3f,\n"
                 "  \"latency_recorded_not_asserted\": {\n"
                 "    \"samples\": %zu,\n"
                 "    \"avg_ms\": %.3f,\n"
                 "    \"max_ms\": %.3f,\n"
                 "    \"p95_ms\": %.3f\n"
                 "  },\n"
                 "  \"timestamp_correlation\": {\n"
                 "    \"source\": \"task-22 channel framing metadata (frame, sequence, "
                 "timestamp_ns)\",\n"
                 "    \"carried_through\": true,\n"
                 "    \"clock\": \"monotonic\"\n"
                 "  },\n"
                 "  \"software_backend_fixture\": {\n"
                 "    \"demonstrated\": %s,\n"
                 "    \"selected_element\": \"%s\",\n"
                 "    \"frames_delivered\": %llu,\n"
                 "    \"frames_unmatched\": %llu,\n"
                 "    \"metadata_identity\": %s,\n"
                 "    \"monotonic_timestamps\": %s,\n"
                 "    \"i420_geometry\": \"%s\",\n"
                 "    \"no_latency_claim\": true,\n"
                 "    \"no_fallback_qualification_claim\": true\n"
                 "  }\n"
                 "}\n",
                 report.selected_element.c_str(), report.is_hardware ? "true" : "false",
                 report.nvidia_cause.c_str(), report.negotiated_caps.c_str(),
                 static_cast<unsigned long long>(report.frames_fed),
                 static_cast<unsigned long long>(report.frames_delivered),
                 static_cast<unsigned long long>(report.frames_unmatched),
                 static_cast<unsigned long long>(report.frames_fed - report.frames_delivered),
                 static_cast<unsigned long long>(report.bytes_fed), report.duration_s,
                 report.throughput_mbps, report.observed_fps, report.latency_samples,
                 report.latency_avg_ms, report.latency_max_ms, report.latency_p95_ms,
                 report.software.demonstrated ? "true" : "false",
                 report.software.selected_element.c_str(),
                 static_cast<unsigned long long>(report.software.frames_delivered),
                 static_cast<unsigned long long>(report.software.frames_unmatched),
                 report.software.metadata_identity ? "true" : "false",
                 report.software.monotonic_timestamps ? "true" : "false",
                 report.software.i420_geometry.c_str());
    std::fclose(out);
}

std::string read_stream(FILE* pipe) {
    std::string output;
    char buffer[512];
    while (std::fgets(buffer, static_cast<int>(sizeof(buffer)), pipe) != nullptr) {
        output += buffer;
    }
    return output;
}

} // namespace

// ---------------------------------------------------------------------------
// Caps negotiation (QA failure scenario lives here: unsupported caps must fail
// negotiation with a typed error, never a crash and never wrong dimensions).
// ---------------------------------------------------------------------------

TEST(ConsumerDecodeCaps, UploadRefusesTenBitBeforeConversion) {
    gst_init(nullptr, nullptr);
    for (const char* caps : {"video/x-h265,bit-depth-luma=(uint)10,bit-depth-chroma=(uint)10",
                            "video/x-vp9,bit-depth-luma=(int)10",
                            "video/x-raw(memory:NVMM),format=P010_10LE",
                            "video/x-raw(memory:NVMM),format=I420_12LE"}) {
        auto* value = gst_caps_from_string(caps);
        ASSERT_NE(value, nullptr);
        EXPECT_TRUE(upload_bit_depth_error(gst_caps_get_structure(value, 0))) << caps;
        gst_caps_unref(value);
    }
    for (const char* caps : {"video/x-h265,bit-depth-luma=(uint)8",
                            "video/x-raw(memory:NVMM),format=NV12"}) {
        auto* value = gst_caps_from_string(caps);
        ASSERT_NE(value, nullptr);
        EXPECT_FALSE(upload_bit_depth_error(gst_caps_get_structure(value, 0))) << caps;
        gst_caps_unref(value);
    }
}

TEST(ConsumerDecodeCaps, UploadPreservesFullRangeAndLeftChromaFromH264) {
    const auto stream = read_file(AA_UPLOAD_COLOUR_FIXTURE);
    ASSERT_FALSE(stream.empty());
    std::shared_ptr<const UploadFrame> upload;
    DecodeConfig config;
    config.caps = kFallbackCaps;
    config.on_frame = [&](const DecodedFrame& frame) { upload = frame.upload; };
    auto helper = DecodeHelperTestAccess::open_software_upload(std::move(config));
    ASSERT_TRUE(helper) << static_cast<int>(helper.error().code());
    ASSERT_TRUE(helper.value().submit(VideoAccessUnit{0, 0, kTimestampBaseNs, true, stream}));
    ASSERT_TRUE(helper.value().end_of_stream());
    const auto pumped = helper.value().pump(Milliseconds{2000});
    ASSERT_TRUE(pumped) << static_cast<int>(pumped.error().code());
    ASSERT_EQ(pumped.value(), 1U);
    ASSERT_NE(upload, nullptr);
    EXPECT_EQ(upload->range, YuvRange::full);
    EXPECT_EQ(upload->matrix, YuvMatrix::unspecified);
    EXPECT_TRUE(upload->chroma_cosited_x);
    EXPECT_FALSE(upload->chroma_cosited_y);
}

TEST(ConsumerDecodeCaps, UploadSpsAfterEmptyNalIsStillFound) {
    // "00 00 01" directly followed by another start code is an empty NAL; the
    // SPS after it must still be parsed (Neon review of #279).
    const auto stream = read_file(AA_UPLOAD_COLOUR_FIXTURE);
    ASSERT_GT(stream.size(), 4U);
    std::string detail;
    const auto plain = aa::consumer::upload_h264::annex_b_colour(stream, detail);
    ASSERT_TRUE(plain);
    ASSERT_TRUE(plain.value().has_value());
    // Start the AU at the SPS's own start code, preceded by an empty NAL.
    const std::array<std::uint8_t, 4> sps_start{0, 0, 1, 0x67};
    const auto sps = std::search(stream.begin(), stream.end(), sps_start.begin(), sps_start.end());
    ASSERT_NE(sps, stream.end());
    std::vector<std::uint8_t> padded{0, 0, 1};
    padded.insert(padded.end(), sps, stream.end());
    const auto colour = aa::consumer::upload_h264::annex_b_colour(padded, detail);
    ASSERT_TRUE(colour);
    ASSERT_TRUE(colour.value().has_value());
    EXPECT_EQ(*colour.value(), *plain.value());
}

aa::core::Result<UploadColour> parse_upload_caps(const char* text, std::string& detail) {
    gst_init(nullptr, nullptr);
    const auto caps = std::unique_ptr<GstCaps, decltype(&gst_caps_unref)>{
        gst_caps_from_string(text), gst_caps_unref};
    EXPECT_NE(caps, nullptr);
    if (!caps) { return aa::Error{ErrorCode::invalid_argument}; }
    return upload_colour(gst_caps_get_structure(caps.get(), 0), detail);
}

TEST(ConsumerDecodeCaps, UploadUsesBt709WhenNvdecReportsBt601) {
    std::string detail;
    const auto parser = parse_upload_caps("video/x-h264,colorimetry=bt709", detail);
    const auto decoder = parse_upload_caps("video/x-raw,format=NV12,colorimetry=bt601", detail);
    ASSERT_TRUE(parser);
    ASSERT_TRUE(decoder);
    // 720p fixture SPS with limited-range BT.709 VUI.
    constexpr std::array<std::uint8_t, 22> annex_b_sps{
        0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0xc0, 0x1f, 0x8c, 0x8d, 0x40,
        0x28, 0x02, 0xdd, 0x35, 0x01, 0x01, 0x01, 0x07, 0x84, 0x42, 0x35};
    const auto sps = upload_h264::annex_b_colour(annex_b_sps, detail);
    ASSERT_TRUE(sps) << detail;
    ASSERT_TRUE(sps.value());
    EXPECT_EQ(*sps.value(), parser.value());
    for (const auto& vui : {*sps.value(), UploadColour{}}) {
        std::optional<DecodeColourDisagreement> diagnostic;
        const auto no_conv = resolve_upload_colour(vui, parser.value(), decoder.value(),
                                                   true, false, diagnostic, detail);
        ASSERT_TRUE(no_conv) << detail;
        EXPECT_EQ(no_conv.value().colour.matrix, GST_VIDEO_COLOR_MATRIX_BT709);
        EXPECT_EQ(no_conv.value().colour.range, GST_VIDEO_COLOR_RANGE_16_235);
        ASSERT_TRUE(diagnostic);
        EXPECT_EQ(decode_colour_json(*diagnostic),
            "{\"event\":\"video_colour\",\"source\":\"stream\","
            "\"decoder_caps\":\"bt601, chroma-site=0\",\"stream\":\"bt709, chroma-site=0\"}");

        std::optional<DecodeColourDisagreement> conv_diag;
        const auto with_conv = resolve_upload_colour(vui, parser.value(), decoder.value(),
                                                     true, true, conv_diag, detail);
        ASSERT_TRUE(with_conv) << detail;
        EXPECT_EQ(with_conv.value().colour.matrix, GST_VIDEO_COLOR_MATRIX_BT601);
        EXPECT_EQ(with_conv.value().colour.range, GST_VIDEO_COLOR_RANGE_16_235);
        ASSERT_TRUE(conv_diag);
        EXPECT_EQ(decode_colour_json(*conv_diag), decode_colour_json(*diagnostic));
    }
}

TEST(ConsumerDecodeCaps, UploadKeepsFullRangeAndLeftChromaWithNumericNvdecCaps) {
    std::string detail;
    const auto decoder = parse_upload_caps("video/x-raw,format=NV12,colorimetry=1:4:16:4", detail);
    ASSERT_TRUE(decoder) << detail;
    const auto sps = upload_h264::annex_b_colour(read_file(AA_UPLOAD_COLOUR_FIXTURE), detail);
    ASSERT_TRUE(sps) << detail;
    ASSERT_TRUE(sps.value());
    {
        std::optional<DecodeColourDisagreement> diagnostic;
        const auto result = resolve_upload_colour(*sps.value(), {}, decoder.value(),
                                                  true, false, diagnostic, detail);
        ASSERT_TRUE(result) << detail;
        EXPECT_EQ(result.value().colour.range, GST_VIDEO_COLOR_RANGE_0_255);
        EXPECT_EQ(result.value().chroma, GST_VIDEO_CHROMA_SITE_MPEG2);
        EXPECT_EQ(result.value().colour.matrix, GST_VIDEO_COLOR_MATRIX_UNKNOWN);
        EXPECT_FALSE(diagnostic);
    }
    {
        // With nvvidconv, full range with no matrix is converted to limited-range BT.601
        // while chroma siting stays intact (#474 row 5).
        std::optional<DecodeColourDisagreement> diagnostic;
        const auto result = resolve_upload_colour(*sps.value(), {}, decoder.value(),
                                                  true, true, diagnostic, detail);
        ASSERT_TRUE(result) << detail;
        EXPECT_EQ(result.value().colour.matrix, GST_VIDEO_COLOR_MATRIX_BT601);
        EXPECT_EQ(result.value().colour.range, GST_VIDEO_COLOR_RANGE_16_235);
        EXPECT_EQ(result.value().chroma, GST_VIDEO_CHROMA_SITE_MPEG2);
        EXPECT_FALSE(diagnostic);
    }
}

TEST(ConsumerDecodeCaps, UploadAcceptsMatchingBt709Caps) {
    std::string detail;
    const auto parser = parse_upload_caps("video/x-h264,colorimetry=bt709", detail);
    const auto decoder = parse_upload_caps("video/x-raw,format=NV12,colorimetry=bt709", detail);
    ASSERT_TRUE(parser);
    ASSERT_TRUE(decoder);
    std::optional<DecodeColourDisagreement> diagnostic;
    const auto result = resolve_upload_colour({}, parser.value(), decoder.value(),
                                              true, true, diagnostic, detail);
    ASSERT_TRUE(result) << detail;
    EXPECT_EQ(result.value().colour.matrix, GST_VIDEO_COLOR_MATRIX_BT601);
    EXPECT_EQ(result.value().colour.range, GST_VIDEO_COLOR_RANGE_16_235);
    EXPECT_FALSE(diagnostic);
}

TEST(ConsumerDecodeCaps, UploadPreservesUnspecifiedForNvdecDefaultCaps) {
    std::string detail;
    const auto decoder = parse_upload_caps("video/x-raw,format=NV12,colorimetry=bt601", detail);
    ASSERT_TRUE(decoder);
    std::optional<DecodeColourDisagreement> diagnostic;
    const auto result = resolve_upload_colour({}, {}, decoder.value(), true, true, diagnostic, detail);
    ASSERT_TRUE(result) << detail;
    EXPECT_EQ(result.value().colour.matrix, GST_VIDEO_COLOR_MATRIX_UNKNOWN);
    EXPECT_EQ(result.value().colour.range, GST_VIDEO_COLOR_RANGE_UNKNOWN);
    EXPECT_FALSE(diagnostic);
}

TEST(ConsumerDecodeCaps, UploadNvvidconvMatchesMeasuredTable) {
    // All five measured rows from issue #474, plus no-VUI and BT.601 full-range.
    struct Case {
        const char* name;
        GstVideoColorMatrix stream_matrix;
        GstVideoColorRange stream_range;
        const char* decoder_caps;
        GstVideoColorMatrix nv_matrix;
        GstVideoColorRange nv_range;
    };
    const std::array<Case, 7> cases{{
        {"bt709_limited", GST_VIDEO_COLOR_MATRIX_BT709, GST_VIDEO_COLOR_RANGE_16_235,
         "video/x-raw,format=NV12,colorimetry=bt709",
         GST_VIDEO_COLOR_MATRIX_BT601, GST_VIDEO_COLOR_RANGE_16_235},
        {"bt709_full", GST_VIDEO_COLOR_MATRIX_BT709, GST_VIDEO_COLOR_RANGE_0_255,
         "video/x-raw,format=NV12,colorimetry=1:3:5:1",
         GST_VIDEO_COLOR_MATRIX_BT601, GST_VIDEO_COLOR_RANGE_16_235},
        {"bt601_limited", GST_VIDEO_COLOR_MATRIX_BT601, GST_VIDEO_COLOR_RANGE_16_235,
         "video/x-raw,format=NV12,colorimetry=bt601",
         GST_VIDEO_COLOR_MATRIX_BT601, GST_VIDEO_COLOR_RANGE_16_235},
        {"no_matrix_limited", GST_VIDEO_COLOR_MATRIX_UNKNOWN, GST_VIDEO_COLOR_RANGE_16_235,
         "video/x-raw,format=NV12,colorimetry=bt601",
         GST_VIDEO_COLOR_MATRIX_UNKNOWN, GST_VIDEO_COLOR_RANGE_16_235},
        {"no_matrix_full", GST_VIDEO_COLOR_MATRIX_UNKNOWN, GST_VIDEO_COLOR_RANGE_0_255,
         "video/x-raw,format=NV12,colorimetry=1:4:16:4",
         GST_VIDEO_COLOR_MATRIX_BT601, GST_VIDEO_COLOR_RANGE_16_235},
        {"no_matrix_unspecified_range", GST_VIDEO_COLOR_MATRIX_UNKNOWN, GST_VIDEO_COLOR_RANGE_UNKNOWN,
         "video/x-raw,format=NV12,colorimetry=bt601",
         GST_VIDEO_COLOR_MATRIX_UNKNOWN, GST_VIDEO_COLOR_RANGE_UNKNOWN},
        {"bt601_full", GST_VIDEO_COLOR_MATRIX_BT601, GST_VIDEO_COLOR_RANGE_0_255,
         "video/x-raw,format=NV12,colorimetry=1:4:5:3",
         GST_VIDEO_COLOR_MATRIX_BT601, GST_VIDEO_COLOR_RANGE_16_235},
    }};
    for (const auto& entry : cases) {
        SCOPED_TRACE(entry.name);
        std::string detail;
        UploadColour sps;
        sps.colour.matrix = entry.stream_matrix;
        sps.colour.range = entry.stream_range;
        const auto decoder = parse_upload_caps(entry.decoder_caps, detail);
        ASSERT_TRUE(decoder) << detail;

        // NVIDIA path (nvv4l2decoder + nvvidconv): output matches converted pixels.
        std::optional<DecodeColourDisagreement> nv_diag;
        const auto nv = resolve_upload_colour(sps, {}, decoder.value(), true, true, nv_diag, detail);
        ASSERT_TRUE(nv) << detail;
        EXPECT_EQ(nv.value().colour.matrix, entry.nv_matrix);
        EXPECT_EQ(nv.value().colour.range, entry.nv_range);

        // Software path (avdec_h264, no nvvidconv): stream matrix and range stay unchanged.
        std::optional<DecodeColourDisagreement> sw_diag;
        const auto sw = resolve_upload_colour(sps, {}, UploadColour{}, false, false, sw_diag, detail);
        ASSERT_TRUE(sw) << detail;
        EXPECT_EQ(sw.value().colour.matrix, entry.stream_matrix);
        EXPECT_EQ(sw.value().colour.range, entry.stream_range);
    }
}

TEST(ConsumerDecodeCaps, UploadIgnoresConflictingDecoderHdrFields) {
    std::string detail;
    const auto sps = parse_upload_caps("video/x-h264,colorimetry=bt709", detail);
    const auto parser = parse_upload_caps("video/x-h264,colorimetry=bt601", detail);
    const auto decoder = parse_upload_caps("video/x-raw,format=NV12,colorimetry=bt2100-pq", detail);
    ASSERT_TRUE(sps);
    ASSERT_TRUE(parser);
    ASSERT_TRUE(decoder);
    std::optional<DecodeColourDisagreement> diagnostic;
    const auto result = resolve_upload_colour(sps.value(), parser.value(), decoder.value(),
                                               true, true, diagnostic, detail);
    ASSERT_TRUE(result) << detail;
    EXPECT_EQ(result.value().colour.matrix, GST_VIDEO_COLOR_MATRIX_BT601);
    EXPECT_EQ(result.value().colour.range, GST_VIDEO_COLOR_RANGE_16_235);
    ASSERT_TRUE(diagnostic);
    EXPECT_EQ(diagnostic->stream, "bt709, chroma-site=0");
}

TEST(ConsumerDecodeCaps, UploadRejectsUnsupportedSignalledTransferWithDetail) {
    std::string detail;
    const auto parser = parse_upload_caps("video/x-h264,colorimetry=2:3:14:1", detail);
    const auto decoder = parse_upload_caps("video/x-raw,format=NV12,colorimetry=bt709", detail);
    ASSERT_TRUE(parser);
    ASSERT_TRUE(decoder);
    std::optional<DecodeColourDisagreement> diagnostic;
    const auto result = resolve_upload_colour({}, parser.value(), decoder.value(),
                                              true, true, diagnostic, detail);
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code(), ErrorCode::colour_unsupported);
    EXPECT_EQ(detail, "parser caps: transfer=14 (2:3:14:1, chroma-site=0)");
    EXPECT_FALSE(diagnostic);
}

namespace {

std::array<int, 3> yuv_to_rgb(std::uint8_t y, std::uint8_t u, std::uint8_t v,
                              YuvMatrix matrix, YuvRange range, int height) {
    const bool bt709 = matrix == YuvMatrix::bt709 ||
        (matrix == YuvMatrix::unspecified && height >= 720);
    const bool full = range == YuvRange::full;
    const double kr = bt709 ? 0.2126 : 0.299;
    const double kb = bt709 ? 0.0722 : 0.114;
    const double kg = 1.0 - kr - kb;
    const double yn = full ? (static_cast<double>(y) / 255.0)
                           : ((static_cast<double>(y) - 16.0) / 219.0);
    const double un = full ? ((static_cast<double>(u) - 128.0) / 255.0)
                           : ((static_cast<double>(u) - 128.0) / 224.0);
    const double vn = full ? ((static_cast<double>(v) - 128.0) / 255.0)
                           : ((static_cast<double>(v) - 128.0) / 224.0);
    const auto to_byte = [](double channel) {
        return static_cast<int>(std::lround(std::clamp(channel, 0.0, 1.0) * 255.0));
    };
    return {
        to_byte(yn + 2.0 * (1.0 - kr) * vn),
        to_byte(yn - 2.0 * kb * (1.0 - kb) / kg * un - 2.0 * kr * (1.0 - kr) / kg * vn),
        to_byte(yn + 2.0 * (1.0 - kb) * un),
    };
}

std::array<std::uint8_t, 3> centre_yuv(const UploadFrame& upload,
                                       std::uint16_t width, std::uint16_t height) {
    const std::size_t cx = width / 2U;
    const std::size_t cy = height / 2U;
    const std::size_t y_idx = upload.planes[0].offset + cy * upload.planes[0].stride + cx;
    const std::size_t u_idx = upload.planes[1].offset + (cy / 2U) * upload.planes[1].stride + (cx / 2U);
    const std::size_t v_idx = upload.planes[2].offset + (cy / 2U) * upload.planes[2].stride + (cx / 2U);
    return {upload.bytes.at(y_idx), upload.bytes.at(u_idx), upload.bytes.at(v_idx)};
}

std::vector<std::uint8_t> encode_flat_h264_au(std::uint16_t width, std::uint16_t height,
                                              std::uint8_t y, std::uint8_t u, std::uint8_t v,
                                              const char* colorimetry) {
    gst_init(nullptr, nullptr);
    for (const char* name : {"appsrc", "x264enc", "capsfilter", "h264parse", "appsink"}) {
        GstElementFactory* factory = gst_element_factory_find(name);
        if (!factory) { return {}; }
        gst_object_unref(factory);
    }
    GstElement* pipeline = gst_pipeline_new("aa_flat_bt709_enc");
    GstElement* src = gst_element_factory_make("appsrc", "src");
    GstElement* enc = gst_element_factory_make("x264enc", "enc");
    GstElement* profile_caps = gst_element_factory_make("capsfilter", "profile_caps");
    GstElement* parser = gst_element_factory_make("h264parse", "parser");
    GstElement* sink = gst_element_factory_make("appsink", "sink");
    if (!pipeline || !src || !enc || !profile_caps || !parser || !sink) {
        if (pipeline) { gst_object_unref(pipeline); }
        if (src) { gst_object_unref(src); }
        if (enc) { gst_object_unref(enc); }
        if (profile_caps) { gst_object_unref(profile_caps); }
        if (parser) { gst_object_unref(parser); }
        if (sink) { gst_object_unref(sink); }
        return {};
    }
    GstCaps* raw_caps = gst_caps_new_simple("video/x-raw",
        "format", G_TYPE_STRING, "I420",
        "width", G_TYPE_INT, static_cast<int>(width),
        "height", G_TYPE_INT, static_cast<int>(height),
        "framerate", GST_TYPE_FRACTION, 30, 1,
        "colorimetry", G_TYPE_STRING, colorimetry,
        nullptr);
    g_object_set(src, "caps", raw_caps, "format", GST_FORMAT_TIME, nullptr);
    gst_util_set_object_arg(G_OBJECT(enc), "pass", "quant");
    gst_util_set_object_arg(G_OBJECT(enc), "speed-preset", "ultrafast");
    gst_util_set_object_arg(G_OBJECT(enc), "tune", "zerolatency");
    g_object_set(enc, "bframes", 0, "quantizer", 18, "key-int-max", 1, nullptr);
    GstCaps* enc_caps = gst_caps_new_simple("video/x-h264", "profile", G_TYPE_STRING, "main", nullptr);
    g_object_set(profile_caps, "caps", enc_caps, nullptr);
    gst_caps_unref(enc_caps);
    GstCaps* out_caps = gst_caps_new_simple("video/x-h264",
        "stream-format", G_TYPE_STRING, "byte-stream",
        "alignment", G_TYPE_STRING, "au",
        nullptr);
    g_object_set(sink, "emit-signals", FALSE, "sync", FALSE, "caps", out_caps, nullptr);
    gst_caps_unref(out_caps);

    gst_bin_add_many(GST_BIN(pipeline), src, enc, profile_caps, parser, sink, nullptr);
    std::vector<std::uint8_t> au;
    if (gst_element_link_many(src, enc, profile_caps, parser, sink, nullptr) &&
        gst_element_set_state(pipeline, GST_STATE_PLAYING) != GST_STATE_CHANGE_FAILURE) {
        GstVideoInfo info;
        if (gst_video_info_from_caps(&info, raw_caps)) {
            GstBuffer* buf = gst_buffer_new_allocate(nullptr, info.size, nullptr);
            GstVideoFrame frame;
            if (buf && gst_video_frame_map(&frame, &info, buf, GST_MAP_WRITE)) {
                const std::array<std::uint8_t, 3> fill{y, u, v};
                for (std::uint32_t plane = 0; plane < 3; ++plane) {
                    auto* dst = static_cast<std::uint8_t*>(GST_VIDEO_FRAME_PLANE_DATA(&frame, plane));
                    const auto stride = static_cast<std::size_t>(GST_VIDEO_FRAME_PLANE_STRIDE(&frame, plane));
                    const std::size_t rows = plane == 0 ? height : height / 2U;
                    const std::size_t cols = plane == 0 ? width : width / 2U;
                    for (std::size_t row = 0; row < rows; ++row) {
                        std::memset(dst + row * stride, fill[plane], cols);
                    }
                }
                gst_video_frame_unmap(&frame);
                GST_BUFFER_PTS(buf) = 0;
                GST_BUFFER_DURATION(buf) = 33'333'333ULL;
                if (gst_app_src_push_buffer(GST_APP_SRC(src), buf) == GST_FLOW_OK &&
                    gst_app_src_end_of_stream(GST_APP_SRC(src)) == GST_FLOW_OK) {
                    GstSample* sample = gst_app_sink_try_pull_sample(
                        GST_APP_SINK(sink), 5'000'000'000ULL);
                    if (sample) {
                        GstBuffer* out = gst_sample_get_buffer(sample);
                        GstMapInfo map{};
                        if (out && gst_buffer_map(out, &map, GST_MAP_READ)) {
                            au.assign(map.data, map.data + map.size);
                            gst_buffer_unmap(out, &map);
                        }
                        gst_sample_unref(sample);
                    }
                }
            } else if (buf) {
                gst_buffer_unref(buf);
            }
        }
    }
    gst_caps_unref(raw_caps);
    gst_element_set_state(pipeline, GST_STATE_NULL);
    gst_object_unref(pipeline);
    return au;
}

} // namespace

TEST(ConsumerDecodeCaps, UploadSoftwareBt709FlatPictureMatchesLabel) {
    constexpr std::uint8_t kY = 76;
    constexpr std::uint8_t kU = 109;
    constexpr std::uint8_t kV = 211;
    const auto stream = encode_flat_h264_au(kFallbackCaps.width, kFallbackCaps.height,
                                            kY, kU, kV, "bt709");
    if (stream.empty()) {
        GTEST_SKIP() << "x264enc unavailable on this host";
    }
    std::shared_ptr<const UploadFrame> upload;
    DecodeConfig config;
    config.caps = kFallbackCaps;
    config.on_frame = [&](const DecodedFrame& frame) { upload = frame.upload; };
    auto helper = DecodeHelperTestAccess::open_software_upload(std::move(config));
    ASSERT_TRUE(helper) << static_cast<int>(helper.error().code());
    ASSERT_TRUE(helper.value().submit(VideoAccessUnit{0, 0, kTimestampBaseNs, true, stream}));
    ASSERT_TRUE(helper.value().end_of_stream());
    const auto pumped = helper.value().pump(Milliseconds{2000});
    ASSERT_TRUE(pumped) << static_cast<int>(pumped.error().code());
    ASSERT_EQ(pumped.value(), 1U);
    ASSERT_NE(upload, nullptr);
    EXPECT_EQ(upload->matrix, YuvMatrix::bt709);
    EXPECT_EQ(upload->range, YuvRange::limited);

    const auto px = centre_yuv(*upload, kFallbackCaps.width, kFallbackCaps.height);
    const auto actual_rgb = yuv_to_rgb(px[0], px[1], px[2],
                                       upload->matrix, upload->range, kFallbackCaps.height);
    const auto expected_rgb = yuv_to_rgb(kY, kU, kV,
                                         YuvMatrix::bt709, YuvRange::limited, kFallbackCaps.height);
    for (std::size_t c = 0; c < 3; ++c) {
        EXPECT_NEAR(actual_rgb[c], expected_rgb[c], 5)
            << "channel=" << c << " YUV=(" << int{px[0]} << "," << int{px[1]} << "," << int{px[2]} << ")";
    }
}

TEST(ConsumerDecodeCaps, UploadNvidiaBt709FlatPictureMatchesLabel) {
    const auto report = DecodeHelper::probe_backends(aa::protocol::VideoCodec::h264);
    const bool nvdec_viable = std::any_of(report.backends.begin(), report.backends.end(),
        [](const auto& backend) { return backend.element == "nvv4l2decoder" && backend.viable; });
    if (!nvdec_viable) {
        GTEST_SKIP() << "nvv4l2decoder + nvvidconv unavailable on this host";
    }
    constexpr std::uint8_t kY = 76;
    constexpr std::uint8_t kU = 109;
    constexpr std::uint8_t kV = 211;
    const auto stream = encode_flat_h264_au(kFallbackCaps.width, kFallbackCaps.height,
                                            kY, kU, kV, "bt709");
    if (stream.empty()) {
        GTEST_SKIP() << "x264enc unavailable on this host";
    }

    std::shared_ptr<const UploadFrame> upload;
    DecodeConfig config;
    config.caps = kFallbackCaps;
    config.backend = DecodeBackend::nvidia;
    config.execution = DecodeExecution::worker;
    config.gpu_upload = true;
    config.on_frame = [&](const DecodedFrame& frame) { upload = frame.upload; };
    auto helper = DecodeHelper::open(std::move(config));
    ASSERT_TRUE(helper) << static_cast<int>(helper.error().code());
    ASSERT_TRUE(helper.value().submit(VideoAccessUnit{0, 0, kTimestampBaseNs, true, stream}));
    ASSERT_TRUE(helper.value().end_of_stream());
    for (int attempt = 0; attempt < 20 && !upload; ++attempt) {
        const auto pumped = helper.value().pump(Milliseconds{500});
        ASSERT_TRUE(pumped) << static_cast<int>(pumped.error().code());
    }
    helper.value().close();
    ASSERT_NE(upload, nullptr);
    EXPECT_EQ(upload->matrix, YuvMatrix::bt601);
    EXPECT_EQ(upload->range, YuvRange::limited);

    const auto px = centre_yuv(*upload, kFallbackCaps.width, kFallbackCaps.height);
    const auto actual_rgb = yuv_to_rgb(px[0], px[1], px[2],
                                       upload->matrix, upload->range, kFallbackCaps.height);
    const auto expected_rgb = yuv_to_rgb(kY, kU, kV,
                                         YuvMatrix::bt709, YuvRange::limited, kFallbackCaps.height);
    for (std::size_t c = 0; c < 3; ++c) {
        EXPECT_NEAR(actual_rgb[c], expected_rgb[c], 5)
            << "channel=" << c << " YUV=(" << int{px[0]} << "," << int{px[1]} << "," << int{px[2]} << ")";
    }
}

TEST(ConsumerDecodeCaps, PrimaryProfileNegotiates) {
    DecodeConfig config;
    config.caps = kPrimaryCaps;
    auto helper = DecodeHelper::open(std::move(config));
    ASSERT_TRUE(helper) << static_cast<int>(helper.error().code());
    EXPECT_EQ(helper.value().report().selected_element.empty(), false);
    ASSERT_FALSE(helper.value().report().nvidia_cause.empty());
    const std::string& cause = helper.value().report().nvidia_cause;
    EXPECT_TRUE(cause.rfind("enabled:", 0) == 0 || cause.rfind("disabled:", 0) == 0) << cause;
    helper.value().close();
    EXPECT_TRUE(helper.value().closed());
    helper.value().close(); // idempotent
}

TEST(ConsumerDecodeCaps, FallbackProfileNegotiates) {
    DecodeConfig config;
    config.caps = kFallbackCaps;
    auto helper = DecodeHelper::open(std::move(config));
    ASSERT_TRUE(helper) << static_cast<int>(helper.error().code());
    EXPECT_FALSE(helper.value().report().selected_element.empty());
    helper.value().close();
    EXPECT_TRUE(helper.value().closed());
}

TEST(ConsumerDecodeCaps, FullHdIsAValidDecoderConfiguration) {
    DecodeConfig config;
    config.caps = VideoProfile{1920, 1080, 30};
    auto helper = DecodeHelper::open(std::move(config));
    ASSERT_TRUE(helper);
    EXPECT_FALSE(helper.value().report().selected_element.empty());
}

TEST(ConsumerDecodeCaps, SixtyFpsIsAValidDecoderConfiguration) {
    DecodeConfig config;
    config.caps = VideoProfile{1280, 720, 60};
    auto helper = DecodeHelper::open(std::move(config));
    ASSERT_TRUE(helper);
    EXPECT_FALSE(helper.value().report().selected_element.empty());
}

TEST(ConsumerDecodeCaps, EmptyCapsFailTyped) {
    DecodeConfig config;
    auto helper = DecodeHelper::open(std::move(config));
    ASSERT_FALSE(helper);
    EXPECT_EQ(helper.error().code(), ErrorCode::channel_caps_unsupported);
}

TEST(ConsumerDecodeCaps, PostCloseOperationsFailTyped) {
    DecodeConfig config;
    config.caps = kPrimaryCaps;
    auto helper = DecodeHelper::open(std::move(config));
    ASSERT_TRUE(helper);
    helper.value().close();
    const auto submit = helper.value().submit(
        VideoAccessUnit{0, 0, kTimestampBaseNs, true, std::vector<std::uint8_t>{0, 0, 1, 0x65}});
    ASSERT_FALSE(submit);
    EXPECT_EQ(submit.error().code(), ErrorCode::invalid_argument);
    const auto pump = helper.value().pump(Milliseconds{1});
    ASSERT_FALSE(pump);
    EXPECT_EQ(pump.error().code(), ErrorCode::invalid_argument);
}

// ---------------------------------------------------------------------------
// Happy fixture decode: a valid fixture stream is decoded and delivered via
// callback with monotonic timestamps carrying the channel's
// frame/sequence/timestamp_ns metadata through unchanged. Run once on the
// automatic backend selection and once explicitly on DecodeBackend::software
// (mandatory functional software-backend coverage; gate fix F2).
// ---------------------------------------------------------------------------

struct SentMeta final {
    std::uint64_t frame{};
    std::uint64_t sequence{};
    std::uint64_t timestamp_ns{};
};

struct FixtureRun final {
    std::string failure;
    std::vector<SentMeta> sent;
    std::vector<DecodedFrame> frames;
    std::vector<DecodeCompletion> completions;
    std::vector<double> latencies_ms;
    std::uint64_t bytes_fed{};
    double duration_s{};
    std::string selected_element;
    bool selected_hardware{};
    std::string nvidia_cause;
    std::string negotiated_caps;
    std::uint64_t unmatched{};
    // Negative phase times mean the phase was not reached; diagnostic only.
    double open_s{-1.0};
    double submission_s{-1.0};
    double eos_s{-1.0};
    double pump_s{-1.0};
    double close_s{-1.0};
    std::size_t pump_calls{};
    std::size_t submitted_before_close{};
    std::size_t frames_before_close{};
    std::size_t completions_before_close{};
};

FixtureRun run_fixture_decode(DecodeBackend backend,
                              DecodeExecution execution = DecodeExecution::synchronous,
                              bool paced = false) {
    FixtureRun run;
    const auto stream = read_file(fixture_path());
    if (stream.empty()) {
        run.failure = "fixture missing: " + fixture_path();
        return run;
    }
    const auto units = parse_annexb_units(stream);
    if (units.size() != 90U) {
        run.failure = "fixture grammar drift";
        return run;
    }

    std::vector<std::chrono::steady_clock::time_point> sent_at;
    DecodeConfig config;
    config.caps = kPrimaryCaps;
    config.backend = backend;
    config.execution = execution;
    config.on_completion = [&](const DecodeCompletion& event) {
        run.completions.push_back(event);
    };
    config.on_frame = [&](const DecodedFrame& frame) {
        run.latencies_ms.push_back(
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now()
                                                      - sent_at[frame.frame])
                .count());
        run.frames.push_back(frame);
    };
    const auto open_start = std::chrono::steady_clock::now();
    auto helper = DecodeHelper::open(std::move(config));
    run.open_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - open_start).count();
    if (!helper) {
        run.failure = "open failed, code " + std::to_string(static_cast<int>(helper.error().code()));
        return run;
    }

    const auto start = std::chrono::steady_clock::now();
    const auto finish = [&] {
        run.duration_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        const auto& report = helper.value().report();
        run.selected_element = report.selected_element;
        run.selected_hardware = report.nvidia_enabled;
        run.nvidia_cause = report.nvidia_cause;
        run.negotiated_caps = report.negotiated_caps;
        run.unmatched = report.frames_unmatched;
        run.submitted_before_close = run.sent.size();
        run.frames_before_close = run.frames.size();
        run.completions_before_close = run.completions.size();
        const auto close_start = std::chrono::steady_clock::now();
        helper.value().close();
        run.close_s =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - close_start).count();
    };
    for (std::size_t i = 0; i < units.size(); ++i) {
        const std::uint64_t frame_id = static_cast<std::uint64_t>(i);
        const std::uint64_t sequence = 3 * frame_id + 1;
        const std::uint64_t timestamp_ns = kTimestampBaseNs + frame_id * kFramePeriodNs;
        if (paced) { std::this_thread::sleep_until(start + std::chrono::nanoseconds{i * kFramePeriodNs}); }
        run.sent.push_back(SentMeta{frame_id, sequence, timestamp_ns});
        sent_at.push_back(std::chrono::steady_clock::now());
        run.bytes_fed += units[i].data.size();
        const auto result = helper.value().submit(
            VideoAccessUnit{frame_id, sequence, timestamp_ns, units[i].idr, units[i].data});
        if (!result) {
            run.failure = "submit failed at frame " + std::to_string(frame_id) + ", code "
                + std::to_string(static_cast<int>(result.error().code()));
            run.submission_s =
                std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
            finish();
            return run;
        }
        if (paced) {
            ++run.pump_calls;
            const auto drained = helper.value().pump(Milliseconds{0});
            if (!drained) {
                run.failure = "paced pump failed, code "
                    + std::to_string(static_cast<int>(drained.error().code()));
                finish();
                return run;
            }
        }
    }
    const auto eos_start = std::chrono::steady_clock::now();
    run.submission_s = std::chrono::duration<double>(eos_start - start).count();
    const auto eos = helper.value().end_of_stream();
    const auto pump_start = std::chrono::steady_clock::now();
    run.eos_s = std::chrono::duration<double>(pump_start - eos_start).count();
    if (!eos) {
        run.failure = "end_of_stream failed, code "
            + std::to_string(static_cast<int>(eos.error().code()));
        finish();
        return run;
    }

    std::size_t delivered = run.frames.size();
    for (int poll = 0; poll < 200 && delivered < units.size(); ++poll) {
        ++run.pump_calls;
        const auto drained = helper.value().pump(Milliseconds{50});
        if (!drained) {
            run.failure = "pump failed, code "
                + std::to_string(static_cast<int>(drained.error().code()));
            run.pump_s =
                std::chrono::duration<double>(std::chrono::steady_clock::now() - pump_start).count();
            finish();
            return run;
        }
        delivered += drained.value();
    }
    run.pump_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - pump_start).count();
    finish();
    return run;
}

std::string fixture_diagnostic(const FixtureRun& run, const char* requested_backend) {
    const std::string diagnostic = (::testing::Message()
        << "fixture diagnostic (not qualification): requested_backend=" << requested_backend
        << " failure=\"" << run.failure << "\" selected_element=" << run.selected_element
        << " selected_hardware=" << run.selected_hardware
        << " negotiated_caps=\"" << run.negotiated_caps << "\" unmatched=" << run.unmatched
        << " duration_s=" << run.duration_s
        << " open_s=" << run.open_s << " submission_s=" << run.submission_s
        << " eos_s=" << run.eos_s << " pump_s=" << run.pump_s << " close_s=" << run.close_s
        << " pump_calls=" << run.pump_calls
        << " submitted_before_close=" << run.submitted_before_close
        << " frames_before_close=" << run.frames_before_close
        << " completions_before_close=" << run.completions_before_close).GetString();
    std::fprintf(stderr, "%s\n", diagnostic.c_str());
    return diagnostic;
}

void expect_fixture_delivery(const FixtureRun& run) {
    ASSERT_EQ(run.frames.size(), run.sent.size());
    ASSERT_EQ(run.completions.size(), run.sent.size());
    EXPECT_EQ(run.unmatched, 0U);
    for (std::size_t i = 0; i < run.frames.size(); ++i) {
        const auto& event = run.completions[i];
        EXPECT_EQ(event.frame, run.sent[i].frame);
        EXPECT_EQ(event.sequence, run.sent[i].sequence);
        EXPECT_EQ(event.timestamp_ns, run.sent[i].timestamp_ns);
        ASSERT_TRUE(event.push_returned_ns.has_value());
        ASSERT_TRUE(event.sink_pad_observed_arrival_ns.has_value());
        ASSERT_TRUE(event.pull_returned_ns.has_value());
        ASSERT_TRUE(event.map_copy_started_ns.has_value());
        EXPECT_LE(event.submitted_ns, *event.push_returned_ns);
        EXPECT_LE(*event.push_returned_ns, *event.pull_returned_ns);
        EXPECT_LE(event.submitted_ns, *event.sink_pad_observed_arrival_ns);
        EXPECT_LE(*event.sink_pad_observed_arrival_ns, *event.pull_returned_ns);
        EXPECT_LE(*event.pull_returned_ns, *event.map_copy_started_ns);
        EXPECT_LE(*event.map_copy_started_ns, event.completed_ns);
        EXPECT_EQ(run.frames[i].frame, run.sent[i].frame);
        EXPECT_EQ(run.frames[i].sequence, run.sent[i].sequence);
        EXPECT_EQ(run.frames[i].timestamp_ns, run.sent[i].timestamp_ns);
        if (i > 0) {
            EXPECT_LT(run.frames[i - 1].timestamp_ns, run.frames[i].timestamp_ns);
        }
        EXPECT_EQ(run.frames[i].width, 1280);
        EXPECT_EQ(run.frames[i].height, 720);
        EXPECT_EQ(run.frames[i].i420.size(), 1280U * 720U * 3U / 2U);
        EXPECT_FALSE(run.frames[i].upload);
    }
}

FixtureReport fixture_report;

TEST(ConsumerDecodeFixture, HappyFixtureDecodeDeliversMonotonicFrames) {
    const FixtureRun run = run_fixture_decode(DecodeBackend::automatic);
    SCOPED_TRACE(fixture_diagnostic(run, "automatic"));
    ASSERT_TRUE(run.failure.empty()) << run.failure;
    ASSERT_EQ(run.frames.size(), 90U);
    expect_fixture_delivery(run);

    fixture_report.selected_element = run.selected_element;
    fixture_report.is_hardware = run.selected_hardware;
    fixture_report.nvidia_cause = run.nvidia_cause;
    fixture_report.negotiated_caps = run.negotiated_caps;
    fixture_report.frames_fed = run.sent.size();
    fixture_report.frames_delivered = run.frames.size();
    fixture_report.frames_unmatched = run.unmatched;
    fixture_report.bytes_fed = run.bytes_fed;
    fixture_report.duration_s = run.duration_s;
    fixture_report.throughput_mbps =
        static_cast<double>(run.bytes_fed) * 8.0 / std::max(run.duration_s, 1e-9) / 1e6;
    fixture_report.observed_fps =
        static_cast<double>(run.frames.size()) / std::max(run.duration_s, 1e-9);
    fixture_report.latency_samples = run.latencies_ms.size();
    if (!run.latencies_ms.empty()) {
        double sum = 0.0;
        for (const double sample : run.latencies_ms) {
            sum += sample;
        }
        fixture_report.latency_avg_ms = sum / static_cast<double>(run.latencies_ms.size());
        fixture_report.latency_max_ms = *std::max_element(run.latencies_ms.begin(), run.latencies_ms.end());
        fixture_report.latency_p95_ms = percentile_ms(run.latencies_ms, 0.95);
    }
    // Latency correlation completeness (identity of samples, not a budget).
    EXPECT_EQ(fixture_report.latency_samples, run.frames.size());
    write_fixture_report(fixture_report);
}

TEST(ConsumerDecodeFixture, ForcedSoftwareBackendDeliversFixtureFrames) {
    // Mandatory functional software-backend coverage (gate fix F2): the suite
    // must demonstrate frame delivery through an explicitly software-selected
    // backend. NO latency claim and NO software-fallback QUALIFICATION claim
    // is made here (the latter is a withdrawn claim); this is functional
    // coverage only.
    const FixtureRun run = run_fixture_decode(DecodeBackend::software);
    SCOPED_TRACE(fixture_diagnostic(run, "software"));
    ASSERT_TRUE(run.failure.empty()) << run.failure;

    EXPECT_FALSE(run.selected_hardware);
    const DecodeReport probe = DecodeHelper::probe_backends();
    const auto selected =
        std::find_if(probe.backends.begin(), probe.backends.end(),
                     [&](const BackendCandidate& c) { return c.element == run.selected_element; });
    ASSERT_NE(selected, probe.backends.end());
    EXPECT_FALSE(selected->hardware);
    EXPECT_TRUE(selected->viable);

    ASSERT_EQ(run.frames.size(), 90U);
    expect_fixture_delivery(run);

    fixture_report.software.demonstrated = true;
    fixture_report.software.selected_element = run.selected_element;
    fixture_report.software.frames_delivered = run.frames.size();
    fixture_report.software.frames_unmatched = run.unmatched;
    fixture_report.software.metadata_identity = true;
    fixture_report.software.monotonic_timestamps = true;
    fixture_report.software.i420_geometry = "1280x720";
    write_fixture_report(fixture_report);
}

TEST(ConsumerDecodeFixture, MalformedAccessUnitFailsTypedWithoutCrash) {
    DecodeConfig config;
    config.caps = kPrimaryCaps;
    auto helper = DecodeHelper::open(std::move(config));
    ASSERT_TRUE(helper);

    const std::vector<std::uint8_t> garbage{'N', 'O', 'T', '_', 'A', '_', 'V', 'A', 'L', 'I', 'D'};
    bool typed_failure = false;
    ErrorCode observed = ErrorCode::internal;

    const auto submitted =
        helper.value().submit(VideoAccessUnit{0, 0, kTimestampBaseNs, true, garbage});
    if (!submitted) {
        typed_failure = true;
        observed = submitted.error().code();
    } else {
        const auto eos = helper.value().end_of_stream();
        if (!eos) {
            typed_failure = true;
            observed = eos.error().code();
        } else {
            const auto pumped = helper.value().pump(Milliseconds{2000});
            if (!pumped) {
                typed_failure = true;
                observed = pumped.error().code();
            }
        }
    }

    EXPECT_TRUE(typed_failure) << "malformed access unit must fail typed, not silently";
    EXPECT_EQ(observed, ErrorCode::channel_decode_failed);
    helper.value().close();
    EXPECT_TRUE(helper.value().closed());
}

// ---------------------------------------------------------------------------
// Backend honesty: NVIDIA behind runtime detection, explicit disable with
// recorded cause when absent (the aa-decode-probe honesty pattern).
// ---------------------------------------------------------------------------

TEST(ConsumerDecodeBackend, NvidiaPathIsEnabledOrRecordedDisabled) {
    const DecodeReport probe = DecodeHelper::probe_backends();
    const auto nvidia = std::find_if(probe.backends.begin(), probe.backends.end(),
                                     [](const BackendCandidate& c) { return c.hardware; });
    ASSERT_NE(nvidia, probe.backends.end());
    EXPECT_EQ(nvidia->element, "nvv4l2decoder");
    ASSERT_FALSE(probe.nvidia_cause.empty());

    const bool nvidia_viable =
        std::any_of(probe.backends.begin(), probe.backends.end(),
                    [](const BackendCandidate& c) { return c.hardware && c.viable; });

    DecodeConfig config;
    config.caps = kPrimaryCaps;
    config.backend = DecodeBackend::nvidia;
    auto helper = DecodeHelper::open(std::move(config));
    if (nvidia_viable) {
        ASSERT_TRUE(helper) << static_cast<int>(helper.error().code());
        EXPECT_TRUE(helper.value().report().nvidia_enabled);
        // Selection policy (probe mirror): first viable hardware candidate in
        // the known table, which is nvv4l2decoder when present and nvh264dec
        // otherwise - never an assumed Jetson element.
        const auto selected =
            std::find_if(probe.backends.begin(), probe.backends.end(),
                         [&](const BackendCandidate& c) {
                             return c.element == helper.value().report().selected_element;
                         });
        ASSERT_NE(selected, probe.backends.end());
        EXPECT_TRUE(selected->hardware);
        EXPECT_TRUE(selected->viable);
        helper.value().close();
    } else {
        ASSERT_FALSE(helper);
        EXPECT_EQ(helper.error().code(), ErrorCode::channel_decode_unavailable);
        // Explicit disable with recorded cause, never a silent fallback claim.
        EXPECT_EQ(probe.nvidia_cause.rfind("disabled:", 0), 0U) << probe.nvidia_cause;
    }
}

TEST(ConsumerDecodeBackend, SoftwareRequestRecordsNvidiaDisableCause) {
    const DecodeReport probe = DecodeHelper::probe_backends();
    const bool software_viable =
        std::any_of(probe.backends.begin(), probe.backends.end(),
                    [](const BackendCandidate& c) { return !c.hardware && c.viable; });
    if (!software_viable) {
        GTEST_SKIP() << "no viable host software H.264 decoder on this host";
    }
    DecodeConfig config;
    config.caps = kPrimaryCaps;
    config.backend = DecodeBackend::software;
    auto helper = DecodeHelper::open(std::move(config));
    ASSERT_TRUE(helper) << static_cast<int>(helper.error().code());
    EXPECT_FALSE(helper.value().report().nvidia_enabled);
    EXPECT_EQ(helper.value().report().nvidia_cause.rfind("disabled:", 0), 0U)
        << helper.value().report().nvidia_cause;
    for (const auto& candidate : helper.value().report().backends) {
        if (candidate.element == helper.value().report().selected_element) {
            EXPECT_FALSE(candidate.hardware);
        }
    }
    helper.value().close();
}

TEST(ConsumerDecodeBackend, ProbeBackendsReportsEveryKnownElement) {
    const DecodeReport probe = DecodeHelper::probe_backends();
    ASSERT_EQ(probe.backends.size(), 4U);
    for (const auto& candidate : probe.backends) {
        EXPECT_FALSE(candidate.element.empty());
        EXPECT_FALSE(candidate.cause.empty()) << candidate.element;
        if (candidate.requires_nvmm_conversion && candidate.viable) {
            EXPECT_TRUE(probe.nvmm_conversion_available) << candidate.element;
        }
    }
    EXPECT_FALSE(probe.nvmm_conversion_cause.empty());
    const bool found_nvidia = std::any_of(
        probe.backends.begin(), probe.backends.end(),
        [](const BackendCandidate& c) { return c.element == "nvv4l2decoder"; });
    EXPECT_TRUE(found_nvidia) << "nvv4l2decoder must be reported, never assumed";
}

TEST(ConsumerDecodeBackend, NvmmConversionGatesNvidiaPath) {
    // Synthetic Jetson-shaped table: nvv4l2decoder is READY-viable but emits
    // only video/x-raw(memory:NVMM) while the NVMM conversion (nvvidconv) is
    // absent - the exact output-path gap the policy must close.
    BackendCandidate nv;
    nv.element = "nvv4l2decoder";
    nv.hardware = true;
    nv.requires_nvmm_conversion = true;
    nv.available = true;
    nv.viable = true;
    nv.cause = "Instantiated and transitioned to READY successfully";
    apply_output_path_policy(nv, false);
    EXPECT_FALSE(nv.viable);
    EXPECT_NE(nv.cause.find("nvvidconv"), std::string::npos) << nv.cause;

    BackendCandidate software;
    software.element = "openh264dec";
    software.available = true;
    software.viable = true;
    software.cause = "Instantiated and transitioned to READY successfully";
    apply_output_path_policy(software, false);
    EXPECT_TRUE(software.viable);

    DecodeReport incomplete;
    incomplete.backends = {nv, software};
    incomplete.nvmm_conversion_available = false;

    const auto automatic = select_backend(incomplete, DecodeBackend::automatic);
    EXPECT_TRUE(automatic.usable);
    EXPECT_EQ(automatic.element, "openh264dec");
    EXPECT_FALSE(automatic.nvidia_enabled);
    EXPECT_EQ(automatic.nvidia_cause.rfind("disabled:", 0), 0U) << automatic.nvidia_cause;

    // Explicit NVIDIA request without the complete path must be unusable,
    // which open() maps to channel_decode_unavailable: no silent downgrade.
    const auto explicit_nvidia = select_backend(incomplete, DecodeBackend::nvidia);
    EXPECT_FALSE(explicit_nvidia.usable);
    EXPECT_EQ(explicit_nvidia.nvidia_cause.rfind("disabled:", 0), 0U)
        << explicit_nvidia.nvidia_cause;

    // With the conversion present the same candidate becomes usable and is
    // preferred again.
    BackendCandidate nv_with_conversion;
    nv_with_conversion.element = "nvv4l2decoder";
    nv_with_conversion.hardware = true;
    nv_with_conversion.requires_nvmm_conversion = true;
    nv_with_conversion.available = true;
    nv_with_conversion.viable = true;
    nv_with_conversion.cause = "Instantiated and transitioned to READY successfully";
    apply_output_path_policy(nv_with_conversion, true);
    EXPECT_TRUE(nv_with_conversion.viable);
    DecodeReport complete;
    complete.backends = {nv_with_conversion, software};
    complete.nvmm_conversion_available = true;
    const auto preferred = select_backend(complete, DecodeBackend::automatic);
    EXPECT_TRUE(preferred.usable);
    EXPECT_EQ(preferred.element, "nvv4l2decoder");
    EXPECT_TRUE(preferred.nvidia_enabled);
}

// ---------------------------------------------------------------------------
// aa-decode-probe integration: the helper's runtime detection agrees with the
// probe's discovery (same table, same viability rule, same selection policy)
// and the probe binary smoke-reports the same decoder for the same fixture.
// ---------------------------------------------------------------------------

TEST(ConsumerProbeIntegration, DiscoveryAgreesWithDecodeProbe) {
    // probe_backends() initializes GStreamer; run it before the probe's own
    // discovery so both observe the same registry state.
    const DecodeReport ours = DecodeHelper::probe_backends();
    const aa::decode_probe::DiscoveryResult theirs = aa::decode_probe::discover_decoders("");

    ASSERT_EQ(ours.backends.size(), theirs.candidates.size());
    for (std::size_t i = 0; i < ours.backends.size(); ++i) {
        EXPECT_EQ(ours.backends[i].element, theirs.candidates[i].element_name);
        EXPECT_EQ(ours.backends[i].hardware, theirs.candidates[i].is_hardware);
        EXPECT_EQ(ours.backends[i].available, theirs.candidates[i].available);
        // The probe reports decoder-level READY viability; ours is the
        // complete-output-path viability (decoder + NVMM conversion rule), so
        // the probe's verdict must equal ours after the same policy is applied.
        BackendCandidate expected = ours.backends[i];
        expected.viable = theirs.candidates[i].viable;
        apply_output_path_policy(expected, ours.nvmm_conversion_available);
        EXPECT_EQ(ours.backends[i].viable, expected.viable);
    }

    DecodeConfig config;
    config.caps = kPrimaryCaps;
    auto helper = DecodeHelper::open(std::move(config));
    ASSERT_TRUE(helper) << static_cast<int>(helper.error().code());
    const auto theirs_pick =
        std::find_if(ours.backends.begin(), ours.backends.end(),
                     [&](const BackendCandidate& c) { return c.element == theirs.selected_decoder; });
    ASSERT_NE(theirs_pick, ours.backends.end());
    if (theirs_pick->viable) {
        EXPECT_EQ(helper.value().report().selected_element, theirs.selected_decoder);
        EXPECT_EQ(helper.value().report().nvidia_enabled, theirs.is_hardware_selected);
    } else {
        EXPECT_FALSE(helper.value().report().nvidia_enabled);
        EXPECT_NE(helper.value().report().selected_element, theirs.selected_decoder);
    }
    const std::string selected = helper.value().report().selected_element;
    helper.value().close();

    // Tool-level smoke: the probe binary auto-discovery reports the same
    // decoder for the same fixture (no --decoder flag, so the full
    // discovered_elements table including nvv4l2decoder is reported). No probe
    // budget is asserted here (task-9 reduced scope).
    const std::string command = std::string("\"") + AA_CONSUMER_DECODE_PROBE
        + "\" --profile 1280x720@30 --bitrate 10M"
        + " --duration 1 --fixture \"" + fixture_path() + "\"";
    FILE* pipe = popen(command.c_str(), "r");
    ASSERT_NE(pipe, nullptr);
    const std::string output = read_stream(pipe);
    const int status = pclose(pipe);
    EXPECT_TRUE(WIFEXITED(status)) << "aa-decode-probe crashed";
    EXPECT_NE(output.find("\"decoder\""), std::string::npos) << output;
    EXPECT_NE(output.find(selected), std::string::npos) << output;
    EXPECT_NE(output.find("nvv4l2decoder"), std::string::npos)
        << "probe discovery must always report nvv4l2decoder: " << output;
}

// ---------------------------------------------------------------------------
// Session admission contracts (PR #47 fix round findings 3+4): feed-backlog
// admission counts the incoming AU (subtraction-based, overflow-free) and the
// session's timestamps are valid, strictly increasing and session-unique
// behind a high-water mark that advances only after a successful push. The
// queue-level cases drive the GStreamer-free DecodeSessionState helper
// directly so the admission math is deterministic and never races appsrc.
// ---------------------------------------------------------------------------

TEST(ConsumerDecodeAdmission, OversizedAuRejectedWithEmptyQueue) {
    DecodeSessionState state;
    const std::size_t oversized =
        static_cast<std::size_t>(DecodeSessionState::kMaxFeedBacklogBytes) + 1U;
    const auto admitted = state.admit(FeedLoad{0, oversized}, kTimestampBaseNs);
    ASSERT_FALSE(admitted);
    EXPECT_EQ(admitted.error().code(), ErrorCode::ipc_queue_full);
    EXPECT_FALSE(state.last_accepted_timestamp_ns.has_value());
}

TEST(ConsumerDecodeAdmission, ExactRemainingCapacityAccepted) {
    const std::uint64_t limit = DecodeSessionState::kMaxFeedBacklogBytes;
    DecodeSessionState at_capacity;
    EXPECT_TRUE(at_capacity.admit(FeedLoad{limit - 1024, 1024}, kTimestampBaseNs));
    DecodeSessionState empty;
    EXPECT_TRUE(empty.admit(FeedLoad{0, static_cast<std::size_t>(limit)}, kTimestampBaseNs));
}

TEST(ConsumerDecodeAdmission, OneBytePastRemainingCapacityRejected) {
    const std::uint64_t limit = DecodeSessionState::kMaxFeedBacklogBytes;
    DecodeSessionState state;
    const auto admitted = state.admit(FeedLoad{limit - 1024 + 1, 1024}, kTimestampBaseNs);
    ASSERT_FALSE(admitted);
    EXPECT_EQ(admitted.error().code(), ErrorCode::ipc_queue_full);
}

TEST(ConsumerDecodeAdmission, QueueAtLimitRejectsNonemptyAu) {
    const std::uint64_t limit = DecodeSessionState::kMaxFeedBacklogBytes;
    DecodeSessionState state;
    const auto one_byte = state.admit(FeedLoad{limit, 1}, kTimestampBaseNs);
    ASSERT_FALSE(one_byte);
    EXPECT_EQ(one_byte.error().code(), ErrorCode::ipc_queue_full);
    const auto regular = state.admit(FeedLoad{limit, 4096}, kTimestampBaseNs);
    ASSERT_FALSE(regular);
    EXPECT_EQ(regular.error().code(), ErrorCode::ipc_queue_full);
}

TEST(ConsumerDecodeAdmission, HugeQueueLevelCannotOverflowAdmission) {
    // A saturated byte counter must never wrap the subtraction into acceptance
    // and an oversized payload must be refused before any subtraction.
    const std::uint64_t limit = DecodeSessionState::kMaxFeedBacklogBytes;
    const std::uint64_t huge_levels[] = {DecodeSessionState::kClockTimeNone, limit + 1, limit};
    const std::size_t payloads[] = {std::size_t{1}, static_cast<std::size_t>(limit),
                                    static_cast<std::size_t>(limit) + 1U};
    DecodeSessionState state;
    for (const std::uint64_t queued : huge_levels) {
        for (const std::size_t payload : payloads) {
            const auto admitted = state.admit(FeedLoad{queued, payload}, kTimestampBaseNs);
            ASSERT_FALSE(admitted) << queued << "/" << payload;
            EXPECT_EQ(admitted.error().code(), ErrorCode::ipc_queue_full);
        }
    }
}

TEST(ConsumerDecodeAdmission, QueueRejectionDoesNotConsumeTimestamp) {
    const std::uint64_t limit = DecodeSessionState::kMaxFeedBacklogBytes;
    DecodeSessionState state;
    const auto rejected = state.admit(FeedLoad{limit, 1024}, kTimestampBaseNs);
    ASSERT_FALSE(rejected);
    EXPECT_EQ(rejected.error().code(), ErrorCode::ipc_queue_full);
    EXPECT_FALSE(state.last_accepted_timestamp_ns.has_value());
    // After the backlog drains the SAME timestamp must be admitted.
    const auto retried = state.admit(FeedLoad{0, 1024}, kTimestampBaseNs);
    ASSERT_TRUE(retried) << static_cast<int>(retried.error().code());
    state.accept_timestamp(kTimestampBaseNs);
    EXPECT_EQ(state.last_accepted_timestamp_ns, kTimestampBaseNs);
}

TEST(ConsumerDecodeAdmission, DuplicateDeliveredTimestampRejected) {
    // The high-water mark is not a live-map artifact: once a timestamp was
    // accepted it stays consumed even after its correlation would have been
    // delivered and released (later timestamps accepted below model that).
    DecodeSessionState state;
    ASSERT_TRUE(state.admit(FeedLoad{0, 64}, kTimestampBaseNs));
    state.accept_timestamp(kTimestampBaseNs);
    const std::uint64_t later = kTimestampBaseNs + kFramePeriodNs;
    ASSERT_TRUE(state.admit(FeedLoad{0, 64}, later));
    state.accept_timestamp(later);
    const auto duplicate_first = state.admit(FeedLoad{0, 64}, kTimestampBaseNs);
    ASSERT_FALSE(duplicate_first);
    EXPECT_EQ(duplicate_first.error().code(), ErrorCode::invalid_argument);
    const auto duplicate_last = state.admit(FeedLoad{0, 64}, later);
    ASSERT_FALSE(duplicate_last);
    EXPECT_EQ(duplicate_last.error().code(), ErrorCode::invalid_argument);
}

TEST(ConsumerDecodeAdmission, RegressingTimestampRejected) {
    DecodeSessionState state;
    const std::uint64_t t0 = kTimestampBaseNs;
    const std::uint64_t t1 = kTimestampBaseNs + kFramePeriodNs;
    ASSERT_TRUE(state.admit(FeedLoad{0, 64}, t1));
    state.accept_timestamp(t1);
    const auto regressing = state.admit(FeedLoad{0, 64}, t0);
    ASSERT_FALSE(regressing);
    EXPECT_EQ(regressing.error().code(), ErrorCode::invalid_argument);
    const auto equal = state.admit(FeedLoad{0, 64}, t1);
    ASSERT_FALSE(equal);
    EXPECT_EQ(equal.error().code(), ErrorCode::invalid_argument);
}

TEST(ConsumerDecodeAdmission, ClockTimeNoneRejected) {
    // GST_CLOCK_TIME_NONE (UINT64_MAX) is never a valid AU timestamp, not even
    // as the first one of a session.
    DecodeSessionState state;
    const auto first = state.admit(FeedLoad{0, 64}, DecodeSessionState::kClockTimeNone);
    ASSERT_FALSE(first);
    EXPECT_EQ(first.error().code(), ErrorCode::invalid_argument);
    EXPECT_FALSE(state.last_accepted_timestamp_ns.has_value());
    ASSERT_TRUE(state.admit(FeedLoad{0, 64}, kTimestampBaseNs));
    state.accept_timestamp(kTimestampBaseNs);
    const auto later = state.admit(FeedLoad{0, 64}, DecodeSessionState::kClockTimeNone);
    ASSERT_FALSE(later);
    EXPECT_EQ(later.error().code(), ErrorCode::invalid_argument);
}

TEST(ConsumerDecodeAdmission, ZeroFirstTimestampAccepted) {
    DecodeSessionState state;
    const auto first = state.admit(FeedLoad{0, 64}, 0);
    ASSERT_TRUE(first) << static_cast<int>(first.error().code());
    state.accept_timestamp(0);
    EXPECT_EQ(state.last_accepted_timestamp_ns, 0U);
    const auto next = state.admit(FeedLoad{0, 64}, 1);
    ASSERT_TRUE(next) << static_cast<int>(next.error().code());
}

TEST(ConsumerDecodeAdmission, RejectedSubmissionDoesNotAdvanceTimestamp) {
    DecodeSessionState state;
    ASSERT_TRUE(state.admit(FeedLoad{0, 64}, kTimestampBaseNs));
    state.accept_timestamp(kTimestampBaseNs);
    const std::uint64_t next_ts = kTimestampBaseNs + kFramePeriodNs;
    const std::size_t oversized =
        static_cast<std::size_t>(DecodeSessionState::kMaxFeedBacklogBytes) + 1U;
    const auto rejected = state.admit(FeedLoad{0, oversized}, next_ts);
    ASSERT_FALSE(rejected);
    EXPECT_EQ(rejected.error().code(), ErrorCode::ipc_queue_full);
    ASSERT_TRUE(state.last_accepted_timestamp_ns.has_value());
    EXPECT_EQ(*state.last_accepted_timestamp_ns, kTimestampBaseNs);
    const auto retry = state.admit(FeedLoad{0, 64}, next_ts);
    ASSERT_TRUE(retry) << static_cast<int>(retry.error().code());
    const auto duplicate = state.admit(FeedLoad{0, 64}, kTimestampBaseNs);
    ASSERT_FALSE(duplicate);
    EXPECT_EQ(duplicate.error().code(), ErrorCode::invalid_argument);
}

TEST(ConsumerDecodeAdmission, DuplicateLiveTimestampRejected) {
    // Public-API integration on the forced-software path: a valid fixture
    // frame is submitted once and its still-live timestamp resubmitted, which
    // must fail typed. The resubmission acquires no correlation mapping and
    // consumes no timestamp, so the following strictly-increasing AU is still
    // admitted.
    const DecodeReport probe = DecodeHelper::probe_backends();
    const bool software_viable =
        std::any_of(probe.backends.begin(), probe.backends.end(),
                    [](const BackendCandidate& c) { return !c.hardware && c.viable; });
    if (!software_viable) {
        GTEST_SKIP() << "no viable host software H.264 decoder on this host";
    }
    const auto stream = read_file(fixture_path());
    ASSERT_FALSE(stream.empty()) << "fixture missing: " << fixture_path();
    const auto units = parse_annexb_units(stream);
    ASSERT_GE(units.size(), 2U) << "fixture grammar drift";

    DecodeConfig config;
    config.caps = kPrimaryCaps;
    config.backend = DecodeBackend::software;
    auto helper = DecodeHelper::open(std::move(config));
    ASSERT_TRUE(helper) << static_cast<int>(helper.error().code());

    const VideoAccessUnit au{0, 0, kTimestampBaseNs, units[0].idr, units[0].data};
    const auto first = helper.value().submit(au);
    ASSERT_TRUE(first) << static_cast<int>(first.error().code());

    const auto duplicate = helper.value().submit(au);
    ASSERT_FALSE(duplicate);
    EXPECT_EQ(duplicate.error().code(), ErrorCode::invalid_argument);

    const VideoAccessUnit following{1, 1, kTimestampBaseNs + kFramePeriodNs, units[1].idr,
                                    units[1].data};
    const auto next = helper.value().submit(following);
    ASSERT_TRUE(next) << static_cast<int>(next.error().code());
    helper.value().close();
}

// ---------------------------------------------------------------------------
// Correlation lifecycle (PR #47 fix round): pending correlations are bounded
// in age by the fixed five-second retention timeout (an OPERATIONAL RETENTION
// POLICY, not a latency budget or a qualification claim) and by the 512-entry
// cap. Any of those bounds INVALIDATES THE ENTIRE pending set and arms an IDR
// resync (awaiting_idr): non-IDR AUs are then discarded with
// ipc_consumer_rejected ("discard this AU and resume at an IDR", NOT
// retryable queue-full) until an IDR passes the unchanged timestamp + byte
// admission. These cases drive the GStreamer-free DecodeSessionState helper
// with controlled clocks - the SAME methods DecodeHelper::submit/pump call -
// so the lifecycle is deterministic and never races the pipeline.
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// DecodeHelper::pump integration (real software pipeline, injected clock).
// The clock seam exists only in the aareceiver-consumer-testclock library
// (AA_DECODE_HELPER_TEST_CLOCK); no real five-second sleep and no enlarged
// retention is involved. `clock` is the time every helper read returns, and
// `on_read` runs on every read while `pumping` so a test can move time (or
// land a pipeline error) at an exact point inside pump().
// ---------------------------------------------------------------------------

struct PumpClock final {
    using Clock = DecodeSessionState::Clock;
    Clock::time_point submitted_at{std::chrono::seconds{100}};
    Clock::time_point now{submitted_at};
    bool pumping{false};
    int pump_reads{0};
    std::function<void(int)> on_read{};

    [[nodiscard]] Clock::time_point read() {
        if (pumping) {
            ++pump_reads;
            if (on_read) {
                on_read(pump_reads);
            }
        }
        return now;
    }
};

[[nodiscard]] aa::core::Result<DecodeHelper> open_clocked(PumpClock& clock) {
    DecodeConfig config;
    config.caps = kPrimaryCaps;
    config.backend = DecodeBackend::software;
    return DecodeHelperTestAccess::open(std::move(config), [&clock] { return clock.read(); });
}

// All 90 fixture AUs accepted at clock.now: nothing can be output yet that the
// test has not paid for with a pump() call.
void submit_fixture(DecodeHelper& helper) {
    const auto stream = read_file(fixture_path());
    ASSERT_FALSE(stream.empty()) << "fixture missing: " << fixture_path();
    const auto units = parse_annexb_units(stream);
    ASSERT_EQ(units.size(), 90U) << "fixture grammar drift";
    for (std::uint64_t i = 0; i < units.size(); ++i) {
        const auto ts = kTimestampBaseNs + i * kFramePeriodNs;
        const auto submitted = helper.submit(
            VideoAccessUnit{i, i + 100, ts, units[i].idr, units[i].data});
        ASSERT_TRUE(submitted) << i << ": " << static_cast<int>(submitted.error().code());
    }
}

// The first fixture IDR (negotiates caps and decodes) followed by an accepted
// AU that carries only AUD/SPS/PPS: it owns a correlation but the decoder can
// never output an image for it, so clean EOS strands exactly that one AU. (A
// parameter-only AU on its own never negotiates caps and ends in a pipeline
// error instead of a clean EOS, so it cannot be the first AU.)
std::vector<std::uint8_t> parameters_only_unit() {
    const auto stream = read_file(fixture_path());
    const auto units = parse_annexb_units(stream);
    if (units.empty()) {
        return {};
    }
    const auto& first = units[0].data;
    for (std::size_t i = 0; i + 4 < first.size(); ++i) {
        const std::size_t prefix = first[i] == 0 && first[i + 1] == 0 && first[i + 2] == 1 ? 3U
            : (first[i] == 0 && first[i + 1] == 0 && first[i + 2] == 0 && first[i + 3] == 1 ? 4U : 0U);
        if (prefix != 0U && (first[i + prefix] & 0x1F) == 5) {
            return std::vector<std::uint8_t>(first.begin(),
                first.begin() + static_cast<std::ptrdiff_t>(i));
        }
    }
    return {};
}

void submit_idr_then_stranded(DecodeHelper& helper, const std::vector<std::uint8_t>& parameters) {
    const auto units = parse_annexb_units(read_file(fixture_path()));
    ASSERT_FALSE(units.empty());
    ASSERT_TRUE(helper.submit(VideoAccessUnit{0, 100, kTimestampBaseNs, true, units[0].data}));
    ASSERT_TRUE(helper.submit(
        VideoAccessUnit{1, 101, kTimestampBaseNs + kFramePeriodNs, false, parameters}));
}

DecodeConfig worker_config() {
    return DecodeConfig{kPrimaryCaps, DecodeBackend::software, {}, {}, DecodeExecution::worker};
}

TEST(ConsumerDecodeWorker, CpuBaseline720p30PreservesAllPixelsAndMetadata) {
    const auto synchronous = run_fixture_decode(DecodeBackend::software, DecodeExecution::synchronous, true);
    const auto worker = run_fixture_decode(DecodeBackend::software, DecodeExecution::worker, true);
    SCOPED_TRACE(fixture_diagnostic(synchronous, "software"));
    SCOPED_TRACE(fixture_diagnostic(worker, "software worker"));
    ASSERT_TRUE(synchronous.failure.empty()) << synchronous.failure;
    ASSERT_TRUE(worker.failure.empty()) << worker.failure;
    ASSERT_EQ(synchronous.frames.size(), 90U);
    ASSERT_EQ(worker.frames.size(), 90U);
    expect_fixture_delivery(synchronous);
    expect_fixture_delivery(worker);
    for (std::size_t i = 0; i < worker.frames.size(); ++i) {
        EXPECT_TRUE(worker.frames[i].i420 == synchronous.frames[i].i420) << "frame " << i;
    }
}

TEST(ConsumerDecodeWorker, ReentrantCallbacksStayOnPumpCallerInOrder) {
    const auto units = parse_annexb_units(read_file(fixture_path()));
    ASSERT_EQ(units.size(), 90U);
    const auto caller = std::this_thread::get_id();
    DecodeHelper* decoder = nullptr;
    std::vector<std::uint64_t> frames;
    std::vector<std::uint64_t> completions;
    std::vector<std::thread::id> callback_threads;
    auto config = worker_config();
    config.on_completion = [&](const DecodeCompletion& event) {
        callback_threads.push_back(std::this_thread::get_id());
        completions.push_back(event.frame);
    };
    config.on_frame = [&](const DecodedFrame& frame) {
        callback_threads.push_back(std::this_thread::get_id());
        frames.push_back(frame.frame);
        EXPECT_EQ(completions, frames);
        if (frame.frame == 0) {
            ASSERT_EQ(std::this_thread::get_id(), caller);
            EXPECT_EQ(decoder->report().frames_delivered, 0U);
            const auto nested = decoder->pump(Milliseconds{0});
            ASSERT_TRUE(nested);
            EXPECT_EQ(nested.value(), 0U);
            ASSERT_TRUE(decoder->submit(VideoAccessUnit{12, 112, kTimestampBaseNs + 12 * kFramePeriodNs,
                                                        units[12].idr, units[12].data}));
            ASSERT_TRUE(decoder->end_of_stream());
        }
    };
    DecodeWorkerTestHooks hooks;
    hooks.before_pull = [&](DecodeHelper& backend, Milliseconds) {
        if (frames.empty()) {
            // The third arrival proves that the nested pump would have a
            // second sample available if it could overtake this callback.
            const auto pts = kTimestampBaseNs + 2 * kFramePeriodNs;
            const auto deadline = DecodeSessionState::Clock::now() + std::chrono::seconds{3};
            while (!DecodeHelperTestAccess::sample_arrived(backend, pts) &&
                   DecodeSessionState::Clock::now() < deadline) {
                std::this_thread::sleep_for(std::chrono::milliseconds{1});
            }
            EXPECT_TRUE(DecodeHelperTestAccess::sample_arrived(backend, pts));
        }
    };
    auto opened = DecodeHelperTestAccess::open(std::move(config), DecodeSessionState::Clock::now, hooks);
    ASSERT_TRUE(opened);
    decoder = &opened.value();
    for (std::uint64_t i = 0; i < 12; ++i) {
        ASSERT_TRUE(decoder->submit(VideoAccessUnit{i, i + 100, kTimestampBaseNs + i * kFramePeriodNs,
                                                    units[i].idr, units[i].data}));
    }
    for (int attempt = 0; attempt < 40 && frames.size() < 13; ++attempt) {
        ASSERT_TRUE(decoder->pump(Milliseconds{50}));
    }
    ASSERT_EQ(frames.size(), 13U);
    for (std::size_t i = 0; i < frames.size(); ++i) { EXPECT_EQ(frames[i], i); }
    for (const auto thread : callback_threads) { EXPECT_EQ(thread, caller); }
}

TEST(ConsumerDecodeWorker, CloseCountsQueuedWorkAcrossRepeatedSetup) {
    for (int session = 0; session < 5; ++session) {
        auto config = worker_config();
        config.on_frame = [](const DecodedFrame&) { ADD_FAILURE() << "unexpected publication"; };
        auto decoder = DecodeHelper::open(std::move(config));
        ASSERT_TRUE(decoder);
        ASSERT_NO_FATAL_FAILURE(submit_fixture(decoder.value()));
        decoder.value().close();
        decoder.value().close();
        EXPECT_TRUE(decoder.value().closed());
        EXPECT_EQ(decoder.value().report().frames_lost_close, 90U);
        EXPECT_FALSE(decoder.value().report().worker_fault);
    }
}

TEST(ConsumerDecodeWorker, CloseRacesCallerReleasingAFrame) {
    const auto caller = std::this_thread::get_id();
    std::latch in_callback{1};
    std::latch closed{1};
    std::size_t frames = 0;
    auto config = worker_config();
    config.on_frame = [&](const DecodedFrame& frame) {
        EXPECT_EQ(std::this_thread::get_id(), caller);
        if (++frames == 1) {
            in_callback.count_down();
            closed.wait();
            EXPECT_EQ(frame.i420.size(), 1280U * 720U * 3U / 2U);
        }
    };
    auto decoder = DecodeHelper::open(std::move(config));
    ASSERT_TRUE(decoder);
    ASSERT_NO_FATAL_FAILURE(submit_fixture(decoder.value()));
    ASSERT_TRUE(decoder.value().end_of_stream());
    std::jthread closer{[&] {
        in_callback.wait();
        decoder.value().close();
        closed.count_down();
    }};
    auto pumped = decoder.value().pump(Milliseconds{50});
    for (int attempt = 0; pumped && pumped.value() == 0 && attempt < 100; ++attempt) {
        pumped = decoder.value().pump(Milliseconds{50});
    }
    // Unblock the closer even when a regression prevented any publication.
    if (frames == 0) { in_callback.count_down(); }
    closer.join();
    ASSERT_TRUE(pumped);
    EXPECT_EQ(pumped.value(), 1U);
    EXPECT_EQ(frames, 1U);
    EXPECT_EQ(decoder.value().report().frames_delivered, 1U);
    EXPECT_EQ(decoder.value().report().frames_lost_close, 89U);
}

TEST(ConsumerDecodeWorker, ClockExpiryReportsLossAndRecoveryIdrKeepsTimestamp) {
    PumpClock clock;
    std::vector<std::uint64_t> frames;
    auto config = worker_config();
    config.on_frame = [&](const DecodedFrame& frame) { frames.push_back(frame.frame); };
    auto decoder = DecodeHelperTestAccess::open(std::move(config), [&] { return clock.read(); });
    ASSERT_TRUE(decoder);
    auto& helper = decoder.value();
    ASSERT_NO_FATAL_FAILURE(submit_fixture(helper));
    clock.now += std::chrono::seconds{5};
    const auto expired = helper.pump(Milliseconds{0});
    ASSERT_FALSE(expired);
    EXPECT_EQ(expired.error().code(), ErrorCode::ipc_consumer_rejected);
    EXPECT_EQ(helper.report().frames_lost_retention, 90U);
    EXPECT_TRUE(helper.report().awaiting_idr);
    EXPECT_TRUE(frames.empty());

    const auto units = parse_annexb_units(read_file(fixture_path()));
    ASSERT_EQ(units.size(), 90U);
    const auto ts = kTimestampBaseNs + 90 * kFramePeriodNs;
    const auto non_idr = helper.submit(VideoAccessUnit{90, 190, ts, false, units[1].data});
    ASSERT_FALSE(non_idr);
    EXPECT_EQ(non_idr.error().code(), ErrorCode::ipc_consumer_rejected);
    const auto oversize = helper.submit(VideoAccessUnit{90, 190, ts, true,
        std::vector<std::uint8_t>(DecodeSessionState::kMaxFeedBacklogBytes + 1)});
    ASSERT_FALSE(oversize);
    EXPECT_EQ(oversize.error().code(), ErrorCode::ipc_queue_full);
    EXPECT_TRUE(helper.report().awaiting_idr);
    ASSERT_TRUE(helper.submit(VideoAccessUnit{90, 190, ts, true, units[0].data}));
    EXPECT_FALSE(helper.report().awaiting_idr);
    EXPECT_EQ(helper.report().frames_discarded_awaiting_idr, 1U);
    ASSERT_TRUE(helper.end_of_stream());
    for (int attempt = 0; attempt < 40 && frames.empty(); ++attempt) {
        ASSERT_TRUE(helper.pump(Milliseconds{50}));
    }
    EXPECT_EQ(frames, (std::vector<std::uint64_t>{90}));
    helper.close();
    EXPECT_EQ(helper.report().frames_lost_close, 0U);
}

TEST(ConsumerDecodeWorker, CloseCancelsAnActivePump) {
    std::latch in_backend{1};
    std::latch backend_return{1};
    std::atomic<bool> block{false};
    auto decoder = DecodeHelperTestAccess::open(worker_config(), [&] {
        if (block.exchange(false)) {
            in_backend.count_down();
            backend_return.wait();
        }
        return DecodeSessionState::Clock::now();
    });
    ASSERT_TRUE(decoder);
    block.store(true);
    std::jthread closer{[&] {
        in_backend.wait();
        decoder.value().close();
    }};
    const auto pumped = decoder.value().pump(Milliseconds{10000});
    backend_return.count_down();
    closer.join();
    ASSERT_FALSE(pumped);
    EXPECT_EQ(pumped.error().code(), ErrorCode::cancelled);
    EXPECT_FALSE(decoder.value().report().worker_fault);
}

using namespace std::chrono_literals;

struct WorkerClock final {
    using Clock = DecodeSessionState::Clock;
    std::atomic<std::int64_t> ms{100000};
    [[nodiscard]] Clock::time_point now() const { return Clock::time_point{std::chrono::milliseconds{ms.load()}}; }
    void advance(std::chrono::milliseconds delta) { ms.fetch_add(delta.count()); }
};

TEST(ConsumerDecodeWorker, DelayedOpenAndColdFirstOutputUseSameBudgetThenWatchdogArms) {
    WorkerClock clock;
    DecodeWorkerTestHooks hooks;
    hooks.clock = [&] { return clock.now(); };
    hooks.before_submit = [&](const VideoAccessUnit&) { clock.advance(3s); };
    std::chrono::milliseconds pull_delay{};
    std::latch release{1};
    hooks.before_pull = [&](DecodeHelper&, Milliseconds) {
        clock.advance(pull_delay);
        if (pull_delay == 500ms) { release.wait(); }
    };
    auto config = worker_config();
    std::vector<std::uint64_t> frames;
    config.on_frame = [&](const DecodedFrame& frame) { frames.push_back(frame.frame); };
    const auto initial = clock.now();
    auto decoder = DecodeHelperTestAccess::open(std::move(config), [&] {
        if (clock.now() == initial) { clock.advance(6s); }
        return clock.now();
    }, hooks);
    ASSERT_TRUE(decoder);
    const auto units = parse_annexb_units(read_file(fixture_path()));
    ASSERT_FALSE(units.empty());
    auto& helper = decoder.value();
    ASSERT_TRUE(helper.submit(VideoAccessUnit{0, 100, kTimestampBaseNs, true, units[0].data}));
    ASSERT_TRUE(helper.end_of_stream());
    for (int attempt = 0; attempt < 100 && frames.empty(); ++attempt) {
        ASSERT_TRUE(helper.pump(Milliseconds{20}));
    }
    ASSERT_EQ(frames, (std::vector<std::uint64_t>{0}));
    EXPECT_GE(clock.now() - initial, 9s);
    pull_delay = 499ms;
    ASSERT_TRUE(helper.pump(Milliseconds{0}));
    pull_delay = 500ms;
    const auto timed_out = helper.pump(Milliseconds{0});
    release.count_down();
    ASSERT_FALSE(timed_out);
    EXPECT_EQ(timed_out.error().code(), ErrorCode::channel_decode_timeout);
    EXPECT_TRUE(helper.closed());
    EXPECT_EQ(helper.report().worker_fault, ErrorCode::channel_decode_timeout);
}

void expect_late_stream_matches_sync(bool send_undecodable_input) {
    const auto parameters = parameters_only_unit();
    ASSERT_FALSE(parameters.empty());
    std::vector<std::pair<std::uint64_t, std::uint64_t>> synchronous;
    std::uint64_t synchronous_losses = 0;
    for (auto execution : {DecodeExecution::synchronous, DecodeExecution::worker}) {
        WorkerClock clock;
        DecodeWorkerTestHooks hooks;
        hooks.clock = [&] { return clock.now(); };
        auto config = worker_config();
        config.execution = execution;
        std::vector<std::pair<std::uint64_t, std::uint64_t>> matched;
        config.on_frame = [&](const DecodedFrame& frame) { matched.emplace_back(frame.frame, frame.timestamp_ns); };
        auto decoder = DecodeHelperTestAccess::open(std::move(config), [&] { return clock.now(); }, hooks);
        ASSERT_TRUE(decoder);
        auto& helper = decoder.value();

        for (std::uint64_t step = 0; step <= (send_undecodable_input ? 22U : 25U); ++step) {
            clock.advance(1s);
            if (send_undecodable_input) {
                ASSERT_TRUE(helper.submit({1000 + step, step, step + 1, true, parameters}));
            }
            const auto pumped = helper.pump(Milliseconds{0});
            if (!pumped) {
                ASSERT_TRUE(send_undecodable_input);
                EXPECT_EQ(pumped.error().code(), ErrorCode::ipc_consumer_rejected);
            }
        }
        EXPECT_TRUE(matched.empty());
        if (send_undecodable_input) {
            clock.advance(6s);
            const auto expired = helper.pump(Milliseconds{0});
            ASSERT_FALSE(expired);
            EXPECT_EQ(expired.error().code(), ErrorCode::ipc_consumer_rejected);
        }
        ASSERT_NO_FATAL_FAILURE(submit_fixture(helper));
        ASSERT_TRUE(helper.end_of_stream());
        for (int attempt = 0; attempt < 100 && matched.size() < 90; ++attempt) {
            ASSERT_TRUE(helper.pump(Milliseconds{20}));
        }
        ASSERT_EQ(matched.size(), 90U);
        const auto lost = helper.report().frames_lost_retention;
        if (execution == DecodeExecution::synchronous) {
            synchronous = std::move(matched);
            synchronous_losses = lost;
        } else {
            EXPECT_EQ(matched, synchronous);
            EXPECT_EQ(lost, synchronous_losses);
        }
    }
}

TEST(ConsumerDecodeWorker, IdleForOver25SecondsThenDecodesLikeSync) {
    expect_late_stream_matches_sync(false);
}

TEST(ConsumerDecodeWorker, UndecodableInputFor22SecondsThenDecodesLikeSync) {
    expect_late_stream_matches_sync(true);
}

TEST(ConsumerDecodeWorker, BlockedColdCallUsesRemainingBudgetAfterIdle) {
    WorkerClock clock;
    std::latch release{1};
    bool block = false;
    DecodeWorkerTestHooks hooks;
    hooks.clock = [&] { return clock.now(); };
    hooks.before_pull = [&](DecodeHelper&, Milliseconds) {
        if (block) {
            clock.advance(11s);
            release.wait();
        } else {
            clock.advance(3s);
        }
    };
    const auto opened_at = clock.now();
    auto decoder = DecodeHelperTestAccess::open(worker_config(), [&] {
        if (clock.now() == opened_at) { clock.advance(6s); }
        return clock.now();
    }, hooks);
    ASSERT_TRUE(decoder);
    ASSERT_TRUE(decoder.value().pump(Milliseconds{0}));
    clock.advance(25s);
    block = true;
    const auto exhausted = decoder.value().pump(Milliseconds{0});
    release.count_down();
    ASSERT_FALSE(exhausted);
    EXPECT_EQ(exhausted.error().code(), ErrorCode::channel_decode_timeout);
    EXPECT_TRUE(decoder.value().closed());
}

TEST(ConsumerDecodeWorker, RequestedPumpWaitDoesNotChargeTheColdBudget) {
    WorkerClock clock;
    std::chrono::milliseconds work{0};
    DecodeWorkerTestHooks hooks;
    hooks.clock = [&] { return clock.now(); };
    hooks.before_pull = [&](DecodeHelper&, Milliseconds wait) {
        clock.advance(std::chrono::milliseconds{wait.count} + work);
    };
    auto decoder = DecodeHelperTestAccess::open(worker_config(), [&] { return clock.now(); }, hooks);
    ASSERT_TRUE(decoder);
    // One slow backend call leaves 1 s of the 20 s cold budget.
    work = 19s;
    ASSERT_TRUE(decoder.value().pump(Milliseconds{0}));
    // Waiting 700 ms for input that never comes costs none of it...
    work = 0ms;
    ASSERT_TRUE(decoder.value().pump(Milliseconds{700}));
    // ...so a backend call longer than the 500 ms floor still fits.
    work = 800ms;
    ASSERT_TRUE(decoder.value().pump(Milliseconds{0}));
    // Backend time is charged: 200 ms are left, under the 500 ms floor.
    work = 600ms;
    const auto exhausted = decoder.value().pump(Milliseconds{0});
    ASSERT_FALSE(exhausted);
    EXPECT_EQ(exhausted.error().code(), ErrorCode::channel_decode_timeout);
}

TEST(ConsumerDecodeWorker, OversizeIntakeRejectsWithoutCopyingPayload) {
    DecodeWorkerTestHooks hooks;
    hooks.before_submit = [](const VideoAccessUnit& unit) { EXPECT_TRUE(unit.payload.empty()); };
    auto decoder = DecodeHelperTestAccess::open(worker_config(), DecodeSessionState::Clock::now, hooks);
    ASSERT_TRUE(decoder);
    const auto oversized = decoder.value().submit({0, 1, kTimestampBaseNs, true,
        std::vector<std::uint8_t>(DecodeSessionState::kMaxFeedBacklogBytes + 1)});
    ASSERT_FALSE(oversized);
    EXPECT_EQ(oversized.error().code(), ErrorCode::ipc_queue_full);
}

TEST(ConsumerDecodeWorker, CloseDoesNotCountCapacityLossAgain) {
    const auto parameters = parameters_only_unit();
    ASSERT_FALSE(parameters.empty());
    WorkerClock clock;
    auto decoder = DecodeHelperTestAccess::open(worker_config(), [&] { return clock.now(); });
    ASSERT_TRUE(decoder);
    auto& helper = decoder.value();
    constexpr auto capacity = DecodeSessionState::kMaxPendingCorrelations;
    for (std::size_t i = 0; i < capacity; ++i) {
        ASSERT_TRUE(helper.submit({i, i + 1, i + 1, i == 0, parameters}));
    }
    const auto rejected = helper.submit({capacity, capacity + 1, capacity + 1, false, parameters});
    ASSERT_FALSE(rejected);
    EXPECT_EQ(rejected.error().code(), ErrorCode::ipc_consumer_rejected);
    helper.close();
    EXPECT_EQ(helper.report().frames_lost_capacity, capacity);
    EXPECT_EQ(helper.report().frames_lost_close, 0U);
}

TEST(ConsumerDecodeWorker, HandoffDelayCountsTowardRetention) {
    WorkerClock scheduler;
    PumpClock backend;
    DecodeWorkerTestHooks hooks;
    hooks.clock = [&] { return scheduler.now(); };
    hooks.before_submit = [&](const VideoAccessUnit&) { scheduler.advance(4s); };
    const auto units = parse_annexb_units(read_file(fixture_path()));
    ASSERT_FALSE(units.empty());
    auto decoder = DecodeHelperTestAccess::open(worker_config(), [&] { return backend.read(); }, hooks);
    ASSERT_TRUE(decoder);
    ASSERT_TRUE(decoder.value().submit({0, 100, kTimestampBaseNs, true, units[0].data}));
    backend.now += 1s;
    const auto expired = decoder.value().pump(Milliseconds{0});
    ASSERT_FALSE(expired);
    EXPECT_EQ(expired.error().code(), ErrorCode::ipc_consumer_rejected);
    EXPECT_EQ(decoder.value().report().frames_lost_retention, 1U);
}

TEST(ConsumerDecodeWorker, PumpUsesOnlyTheRemainingCallerBudget) {
    WorkerClock clock;
    std::vector<std::int64_t> slices;
    DecodeWorkerTestHooks hooks;
    hooks.clock = [&] { return clock.now(); };
    hooks.before_pull = [&](DecodeHelper&, Milliseconds wait) {
        slices.push_back(wait.count);
        clock.advance(std::chrono::milliseconds{wait.count});
    };
    auto decoder = DecodeHelperTestAccess::open(worker_config(), [&] { return clock.now(); }, hooks);
    ASSERT_TRUE(decoder);
    ASSERT_TRUE(decoder.value().pump(Milliseconds{0}));
    ASSERT_TRUE(decoder.value().pump(Milliseconds{55}));
    EXPECT_EQ(slices, (std::vector<std::int64_t>{0, 20, 20, 15}));
}

TEST(ConsumerDecodeWorker, CloseBeforeClaimSuppressesOutputAndCountsItAtClose) {
    auto config = worker_config();
    config.on_frame = [](const DecodedFrame&) { ADD_FAILURE() << "frame after close"; };
    config.on_completion = [](const DecodeCompletion&) { ADD_FAILURE() << "completion after close"; };
    DecodeHelper* helper = nullptr;
    DecodeWorkerTestHooks hooks;
    hooks.before_publish = [&] { helper->close(); };
    auto decoder = DecodeHelperTestAccess::open(std::move(config), DecodeSessionState::Clock::now, hooks);
    ASSERT_TRUE(decoder);
    helper = &decoder.value();
    ASSERT_NO_FATAL_FAILURE(submit_fixture(*helper));
    ASSERT_TRUE(helper->end_of_stream());
    for (int attempt = 0; attempt < 100 && !helper->closed(); ++attempt) {
        const auto pumped = helper->pump(Milliseconds{20});
        ASSERT_TRUE(pumped);
        EXPECT_EQ(pumped.value(), 0U);
    }
    EXPECT_TRUE(helper->closed());
    EXPECT_EQ(helper->report().frames_lost_close, 90U);
}

TEST(ConsumerDecodeWorker, CloseFromCallbackStopsPublicationAndCountsRemainder) {
    DecodeHelper* helper = nullptr;
    auto config = worker_config();
    int frames = 0;
    config.on_frame = [&](const DecodedFrame&) {
        ++frames;
        helper->close();
    };
    auto decoder = DecodeHelper::open(std::move(config));
    ASSERT_TRUE(decoder);
    helper = &decoder.value();
    ASSERT_NO_FATAL_FAILURE(submit_fixture(*helper));
    ASSERT_TRUE(helper->end_of_stream());
    for (int attempt = 0; attempt < 100 && frames == 0; ++attempt) {
        ASSERT_TRUE(helper->pump(Milliseconds{20}));
    }
    EXPECT_EQ(frames, 1);
    EXPECT_EQ(helper->report().frames_delivered, 1U);
    EXPECT_EQ(helper->report().frames_lost_close, 89U);
}

TEST(ConsumerDecodeWorker, CallbackRetentionMatchesSynchronousDecode) {
    for (auto execution : {DecodeExecution::synchronous, DecodeExecution::worker}) {
        PumpClock clock;
        auto config = worker_config();
        config.execution = execution;
        std::vector<std::uint64_t> frames;
        config.on_frame = [&](const DecodedFrame& frame) {
            frames.push_back(frame.frame);
            clock.now += 10s;
        };
        DecodeWorkerTestHooks hooks;
        hooks.before_pull = [&](DecodeHelper& backend, Milliseconds) {
            if (!frames.empty()) { return; }
            // The fifth arrival proves four earlier samples have already
            // advanced through appsink. A batched pull must try to take them.
            const auto deadline = DecodeSessionState::Clock::now() + 3s;
            const auto fifth_pts = kTimestampBaseNs + 4 * kFramePeriodNs;
            while (!DecodeHelperTestAccess::sample_arrived(backend, fifth_pts) &&
                   DecodeSessionState::Clock::now() < deadline) {
                std::this_thread::sleep_for(1ms);
            }
            EXPECT_TRUE(DecodeHelperTestAccess::sample_arrived(backend, fifth_pts));
        };
        auto decoder = DecodeHelperTestAccess::open(std::move(config), [&] { return clock.read(); }, hooks);
        ASSERT_TRUE(decoder);
        ASSERT_NO_FATAL_FAILURE(submit_fixture(decoder.value()));
        ASSERT_TRUE(decoder.value().end_of_stream());
        const auto& held = decoder.value().report();
        bool lost = false;
        for (int attempt = 0; attempt < 100 && !lost; ++attempt) {
            const auto pumped = decoder.value().pump(Milliseconds{30});
            if (!pumped) {
                EXPECT_EQ(pumped.error().code(), ErrorCode::ipc_consumer_rejected);
                lost = true;
            }
        }
        EXPECT_TRUE(lost);
        EXPECT_EQ(frames, (std::vector<std::uint64_t>{0}));
        EXPECT_EQ(held.frames_delivered, 1U);
        EXPECT_EQ(held.frames_lost_retention, 89U);
        EXPECT_EQ(held.execution, execution);
    }
}

TEST(ConsumerDecodeWorker, ThrowingCallbackLeavesTheNextFrameAvailable) {
    auto config = worker_config();
    std::vector<std::uint64_t> frames;
    config.on_frame = [&](const DecodedFrame& frame) {
        frames.push_back(frame.frame);
        if (frame.frame == 0) { throw std::runtime_error("test callback"); }
    };
    auto decoder = DecodeHelper::open(std::move(config));
    ASSERT_TRUE(decoder);
    ASSERT_NO_FATAL_FAILURE(submit_fixture(decoder.value()));
    ASSERT_TRUE(decoder.value().end_of_stream());
    bool threw = false;
    for (int attempt = 0; attempt < 100 && !threw; ++attempt) {
        try {
            ASSERT_TRUE(decoder.value().pump(Milliseconds{20}));
        } catch (const std::runtime_error&) {
            threw = true;
        }
    }
    ASSERT_TRUE(threw);
    EXPECT_EQ(decoder.value().report().frames_delivered, 0U);
    for (int attempt = 0; attempt < 100 && frames.size() < 90; ++attempt) {
        ASSERT_TRUE(decoder.value().pump(Milliseconds{20}));
    }
    ASSERT_EQ(frames.size(), 90U);
    for (std::size_t i = 0; i < frames.size(); ++i) { EXPECT_EQ(frames[i], i); }
    EXPECT_EQ(decoder.value().report().frames_delivered, 89U);
}

TEST(ConsumerDecodeWorker, MissingCompletionDoesNotReuseThePreviousFrameEvent) {
    PumpClock clock;
    DecodeWorkerTestHooks hooks;
    std::vector<std::uint64_t> frames;
    std::vector<std::uint64_t> completions;
    auto config = worker_config();
    config.on_frame = [&](const DecodedFrame& frame) { frames.push_back(frame.frame); };
    config.on_completion = [&](const DecodeCompletion& event) {
        EXPECT_EQ(event.execution, DecodeExecution::worker);
        completions.push_back(event.frame);
    };
    hooks.before_pull = [&](DecodeHelper&, Milliseconds) {
        clock.pumping = frames.size() == 1;
        clock.pump_reads = 0;
    };
    clock.on_read = [&](int read) {
        if (read == 4) { clock.now += 5s; }
    };
    auto decoder = DecodeHelperTestAccess::open(std::move(config), [&] { return clock.read(); }, hooks);
    ASSERT_TRUE(decoder);
    ASSERT_NO_FATAL_FAILURE(submit_fixture(decoder.value()));
    ASSERT_TRUE(decoder.value().end_of_stream());
    for (int attempt = 0; attempt < 100 && frames.size() < 2; ++attempt) {
        const auto pumped = decoder.value().pump(Milliseconds{20});
        if (!pumped) { EXPECT_EQ(pumped.error().code(), ErrorCode::ipc_consumer_rejected); }
    }
    EXPECT_EQ(frames, (std::vector<std::uint64_t>{0, 1}));
    EXPECT_EQ(completions, (std::vector<std::uint64_t>{0}));
}

TEST(ConsumerDecodeWorker, OpenErrorsAndWorkerExceptionsStayTyped) {
    auto invalid = worker_config();
    invalid.caps = {};
    const auto unsupported = DecodeHelper::open(std::move(invalid));
    ASSERT_FALSE(unsupported);
    EXPECT_EQ(unsupported.error().code(), ErrorCode::channel_caps_unsupported);

    DecodeWorkerTestHooks hooks;
    hooks.before_submit = [](const VideoAccessUnit&) { throw std::runtime_error("test backend exception"); };
    auto decoder = DecodeHelperTestAccess::open(worker_config(),
        DecodeSessionState::Clock::now, hooks);
    ASSERT_TRUE(decoder);
    const auto failed = decoder.value().submit({0, 100, kTimestampBaseNs, true, {1}});
    ASSERT_FALSE(failed);
    EXPECT_EQ(failed.error().code(), ErrorCode::channel_decode_failed);
    const auto terminal = decoder.value().pump(Milliseconds{0});
    ASSERT_FALSE(terminal);
    EXPECT_EQ(terminal.error().code(), ErrorCode::channel_decode_failed);
}

TEST(ConsumerDecodeWorker, BackendCapsFaultIsTerminalAndCountsAtClose) {
    auto config = worker_config();
    config.caps = kFallbackCaps;
    auto decoder = DecodeHelper::open(std::move(config));
    ASSERT_TRUE(decoder);
    ASSERT_NO_FATAL_FAILURE(submit_fixture(decoder.value()));
    ASSERT_TRUE(decoder.value().end_of_stream());
    bool failed = false;
    for (int attempt = 0; attempt < 100 && !failed; ++attempt) {
        const auto pumped = decoder.value().pump(Milliseconds{20});
        if (!pumped) {
            EXPECT_EQ(pumped.error().code(), ErrorCode::channel_caps_unsupported);
            failed = true;
        }
    }
    ASSERT_TRUE(failed);
    const auto failed_again = decoder.value().pump(Milliseconds{0});
    ASSERT_FALSE(failed_again);
    EXPECT_EQ(failed_again.error().code(), ErrorCode::channel_caps_unsupported);
    decoder.value().close();
    EXPECT_EQ(decoder.value().report().frames_lost_close, 90U);
}

TEST(ConsumerDecodeWorker, RealByteBacklogRejectsAndRetriesTheSameAu) {
    auto units = parse_annexb_units(read_file(fixture_path()));
    ASSERT_EQ(units.size(), 90U);
    std::vector<std::uint64_t> frames;
    auto config = worker_config();
    config.on_frame = [&](const DecodedFrame& frame) { frames.push_back(frame.frame); };
    auto decoder = DecodeHelper::open(std::move(config));
    ASSERT_TRUE(decoder);
    unsigned rejections = 0;
    for (std::size_t i = 0; i < units.size(); ++i) {
        auto payload = std::move(units[i].data);
        payload.insert(payload.end(), {0, 0, 1, 0x0c});
        payload.resize(512 * 1024 - 1, 0xff);
        payload.push_back(0x80);
        const VideoAccessUnit au{i, i + 100, kTimestampBaseNs + i * kFramePeriodNs,
                                 units[i].idr, std::move(payload)};
        auto submitted = decoder.value().submit(au);
        for (int retry = 0; !submitted && retry < 100; ++retry) {
            ASSERT_EQ(submitted.error().code(), ErrorCode::ipc_queue_full);
            ++rejections;
            ASSERT_TRUE(decoder.value().pump(Milliseconds{20}));
            submitted = decoder.value().submit(au);
        }
        ASSERT_TRUE(submitted);
    }
    ASSERT_TRUE(decoder.value().end_of_stream());
    for (int attempt = 0; attempt < 100 && frames.size() < units.size(); ++attempt) {
        ASSERT_TRUE(decoder.value().pump(Milliseconds{20}));
    }
    EXPECT_GT(rejections, 0U);
    ASSERT_EQ(frames.size(), units.size());
    for (std::size_t i = 0; i < frames.size(); ++i) { EXPECT_EQ(frames[i], i); }
    decoder.value().close();
    EXPECT_EQ(decoder.value().report().frames_lost_close, 0U);
}

TEST(ConsumerDecodeWorker, SubmitCancelledAtCloseCountsBackendAcceptanceOnce) {
    const auto units = parse_annexb_units(read_file(fixture_path()));
    ASSERT_FALSE(units.empty());
    std::latch submitting{1};
    std::latch release{1};
    DecodeWorkerTestHooks hooks;
    hooks.before_submit = [&](const VideoAccessUnit&) { submitting.count_down(); release.wait(); };
    auto decoder = DecodeHelperTestAccess::open(worker_config(), DecodeSessionState::Clock::now, hooks);
    ASSERT_TRUE(decoder);
    auto& helper = decoder.value();
    std::jthread closer{[&] { submitting.wait(); helper.close(); }};
    const auto result = helper.submit({0, 100, kTimestampBaseNs, true, units[0].data});
    release.count_down();
    closer.join();
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code(), ErrorCode::cancelled);
    EXPECT_EQ(helper.report().frames_lost_close, 1U);
}

TEST(ConsumerDecodeWorker, EosLossIsReportedOnceAfterFrameDelivery) {
    std::vector<std::uint64_t> frames;
    auto config = worker_config();
    config.on_frame = [&](const DecodedFrame& frame) { frames.push_back(frame.frame); };
    auto decoder = DecodeHelper::open(std::move(config));
    ASSERT_TRUE(decoder);
    const auto parameters = parameters_only_unit();
    ASSERT_FALSE(parameters.empty());
    auto& helper = decoder.value();
    ASSERT_NO_FATAL_FAILURE(submit_idr_then_stranded(helper, parameters));
    ASSERT_TRUE(helper.end_of_stream());
    bool reported = false;
    for (int attempt = 0; attempt < 40 && !reported; ++attempt) {
        const auto drained = helper.pump(Milliseconds{50});
        if (!drained) {
            EXPECT_EQ(drained.error().code(), ErrorCode::ipc_consumer_rejected);
            reported = true;
        }
    }
    EXPECT_TRUE(reported);
    EXPECT_EQ(frames, (std::vector<std::uint64_t>{0}));
    EXPECT_EQ(helper.report().frames_lost_eos, 1U);
    EXPECT_FALSE(helper.report().awaiting_idr);
    const auto drained = helper.pump(Milliseconds{50});
    ASSERT_TRUE(drained);
    EXPECT_EQ(drained.value(), 0U);
    helper.close();
    EXPECT_EQ(helper.report().frames_lost_close, 0U);
}

TEST(ConsumerDecodeWorkerFault, OpenTimeoutQuarantinesUntilCancelledOwnerReturns) {
    struct BackendGate final {
        WorkerClock clock;
        std::latch release{1};
        std::atomic<ErrorCode> open_result{ErrorCode::internal};
    };
    auto gate = std::make_shared<BackendGate>();
    DecodeWorkerTestHooks hooks;
    hooks.clock = [gate] { return gate->clock.now(); };
    hooks.after_open = [gate](std::optional<ErrorCode> result) {
        gate->open_result.store(result.value_or(ErrorCode::internal));
    };
    auto config = worker_config();
    const auto stalled = DecodeHelperTestAccess::open(config, [gate] {
        gate->clock.advance(20s);
        gate->release.wait();
        return gate->clock.now();
    }, hooks);
    const auto refused = DecodeHelper::open(config);
    gate->release.count_down();
    const auto deadline = DecodeSessionState::Clock::now() + 5s;
    auto replacement = DecodeHelper::open(config);
    while (!replacement && replacement.error().code() == ErrorCode::channel_decode_quarantined &&
           DecodeSessionState::Clock::now() < deadline) {
        std::this_thread::sleep_for(5ms);
        replacement = DecodeHelper::open(config);
    }
    ASSERT_FALSE(stalled);
    EXPECT_EQ(stalled.error().code(), ErrorCode::channel_decode_timeout);
    ASSERT_FALSE(refused);
    EXPECT_EQ(refused.error().code(), ErrorCode::channel_decode_quarantined);
    EXPECT_TRUE(replacement);
    EXPECT_EQ(gate->open_result.load(), ErrorCode::cancelled);
}

TEST(ConsumerDecodeWorkerFault, CloseDuringColdStartIsBoundedAndQuarantineClears) {
    struct BackendGate final {
        std::latch in_pull{1};
        std::latch release{1};
    };
    auto gate = std::make_shared<BackendGate>();
    DecodeWorkerTestHooks hooks;
    hooks.before_pull = [gate](DecodeHelper&, Milliseconds) {
        gate->in_pull.count_down();
        gate->release.wait();
    };
    auto decoder = DecodeHelperTestAccess::open(worker_config(), DecodeSessionState::Clock::now, hooks);
    ASSERT_TRUE(decoder);
    auto& helper = decoder.value();
    std::jthread closer{[&] { gate->in_pull.wait(); helper.close(); }};
    const auto started = DecodeSessionState::Clock::now();
    const auto cancelled = helper.pump(Milliseconds{30000});
    closer.join();
    const auto elapsed = DecodeSessionState::Clock::now() - started;
    const auto close_fault = helper.report().worker_fault;
    auto config = worker_config();
    const auto refused = DecodeHelper::open(config);
    gate->release.count_down();
    const auto deadline = DecodeSessionState::Clock::now() + 5s;
    auto replacement = DecodeHelper::open(config);
    while (!replacement && replacement.error().code() == ErrorCode::restart_required &&
           DecodeSessionState::Clock::now() < deadline) {
        std::this_thread::sleep_for(5ms);
        replacement = DecodeHelper::open(config);
    }
    EXPECT_GE(elapsed, 1s);
    EXPECT_LT(elapsed, 3s);
    ASSERT_FALSE(cancelled);
    EXPECT_EQ(cancelled.error().code(), ErrorCode::cancelled);
    EXPECT_EQ(close_fault, ErrorCode::restart_required);
    ASSERT_FALSE(refused);
    EXPECT_EQ(refused.error().code(), ErrorCode::restart_required);
    EXPECT_TRUE(replacement);
    EXPECT_NE(helper.report().worker_fault, ErrorCode::restart_required);
}

// A submit interrupted by close() is accepted only after close() gave up on the
// worker: the loss totals the display printed for that session are not final.
TEST(ConsumerDecodeWorkerFault, SubmitAcceptedAfterCloseDeadlineMarksLossIncomplete) {
    class Session final : public aa::display::DecodeSession {
    public:
        explicit Session(DecodeHelper& helper) : helper_(helper) {}
        [[nodiscard]] aa::core::Result<void> submit(const VideoAccessUnit& unit) override {
            return helper_.submit(unit);
        }
        [[nodiscard]] aa::core::Result<void> end_of_stream() override { return helper_.end_of_stream(); }
        [[nodiscard]] aa::core::Result<std::size_t> pump(Milliseconds wait) override {
            return helper_.pump(wait);
        }
        [[nodiscard]] const DecodeReport& report() const noexcept override { return helper_.report(); }
        void close() noexcept override { helper_.close(); }

    private:
        DecodeHelper& helper_;
    };
    struct BackendGate final {
        std::latch in_submit{1};
        std::latch release{1};
    };
    const std::string marker{"{\"event\":\"decode_loss_incomplete\",\"reason\":\"worker_detached\"}"};
    const auto units = parse_annexb_units(read_file(fixture_path()));
    ASSERT_FALSE(units.empty());
    for (const bool stuck : {false, true}) {
        SCOPED_TRACE(stuck ? "stuck past the close deadline" : "returns within the deadline");
        auto gate = std::make_shared<BackendGate>();
        DecodeWorkerTestHooks hooks;
        hooks.before_submit = [gate](const VideoAccessUnit&) {
            gate->in_submit.count_down();
            gate->release.wait();
        };
        auto decoder = DecodeHelperTestAccess::open(worker_config(), DecodeSessionState::Clock::now, hooks);
        ASSERT_TRUE(decoder);
        auto& helper = decoder.value();
        std::vector<std::string> lines;
        aa::display::DecodeLossTelemetry loss;
        aa::display::LossReportingDecodeSession session(
            std::make_unique<Session>(helper), loss,
            [&lines](std::string line) { lines.push_back(std::move(line)); });
        // The raw helper closes while submit is inside the backend. The wrapper's
        // close, which reads the report, comes after submit has returned.
        std::jthread closer{[&] { gate->in_submit.wait(); helper.close(); }};
        const auto submitted = session.submit({0, 100, kTimestampBaseNs, true, units[0].data});
        if (!stuck) { gate->release.count_down(); }
        closer.join();
        session.close();
        ASSERT_FALSE(submitted);
        EXPECT_EQ(submitted.error().code(), ErrorCode::cancelled);
        if (!stuck) {
            EXPECT_EQ(lines, (std::vector<std::string>{
                "{\"event\":\"decode_loss\",\"reason\":\"session_closed\",\"count\":1,"
                "\"awaiting_idr\":false}"}));
            continue;
        }
        EXPECT_EQ(std::count_if(lines.begin(), lines.end(), [](const std::string& line) {
            return line.find("\"event\":\"decode_loss\"") != std::string::npos;
        }), 0);
        ASSERT_EQ(std::count(lines.begin(), lines.end(), marker), 1);
        EXPECT_EQ(lines.back(), marker);
        EXPECT_EQ(helper.report().frames_lost_close, 0U);
        gate->release.count_down();
        const auto deadline = DecodeSessionState::Clock::now() + 5s;
        while (helper.report().worker_fault && DecodeSessionState::Clock::now() < deadline) {
            std::this_thread::sleep_for(5ms);
        }
        EXPECT_EQ(helper.report().frames_lost_close, 1U); // accepted after the display's last look
    }
}

// First decode slower than retention, observed by the BLOCKING PULL: the clock
// is inside the window at pump entry (4 s) and past it when the first pull
// returns (9 s). A pump-entry check alone passes here, so only the post-pull
// check can report the loss. The report reference is taken BEFORE pump() to
// prove pump itself refreshes it.
TEST(ConsumerDecodeCorrelation, PumpBlockingPullCrossingRetentionReportsLoss) {
    PumpClock clock;
    auto helper = open_clocked(clock);
    ASSERT_TRUE(helper) << static_cast<int>(helper.error().code());
    submit_fixture(helper.value());
    if (::testing::Test::HasFatalFailure()) {
        return;
    }
    const DecodeReport& held = helper.value().report();
    EXPECT_EQ(held.frames_lost_retention, 0U);

    clock.now = clock.submitted_at + std::chrono::seconds{4};
    clock.on_read = [&clock](int read) {
        if (read == 2) { // first read = pump-entry check, second = pull return
            clock.now = clock.submitted_at + std::chrono::seconds{9};
        }
    };
    clock.pumping = true;
    const auto pumped = helper.value().pump(Milliseconds{10000});
    clock.pumping = false;
    ASSERT_FALSE(pumped) << "accepted frames disappeared behind a successful pump";
    EXPECT_EQ(pumped.error().code(), ErrorCode::ipc_consumer_rejected);
    EXPECT_EQ(clock.pump_reads, 2) << "loss must be raised by the post-pull check";
    EXPECT_EQ(held.frames_lost_retention, 90U);
    EXPECT_EQ(held.frames_lost_capacity, 0U);
    EXPECT_EQ(held.frames_lost_eos, 0U);
    EXPECT_TRUE(held.awaiting_idr);
    EXPECT_EQ(held.frames_delivered, 0U);
    // The late first sample is released, never delivered to the callback.
    EXPECT_EQ(held.frames_unmatched, 1U);

    // One notice per loss episode; the pump is nonterminal and the counter stays.
    const auto resumed = helper.value().pump(Milliseconds{0});
    EXPECT_TRUE(resumed);
    EXPECT_EQ(held.frames_lost_retention, 90U);
}

// Same loss, observed at pump ENTRY (no pull happens before the notice): the
// other expiry path, genuinely different from the blocking-pull one.
TEST(ConsumerDecodeCorrelation, PumpEntryExpiryReportsLossBeforeAnyPull) {
    PumpClock clock;
    auto helper = open_clocked(clock);
    ASSERT_TRUE(helper) << static_cast<int>(helper.error().code());
    submit_fixture(helper.value());
    if (::testing::Test::HasFatalFailure()) {
        return;
    }
    const DecodeReport& held = helper.value().report();

    clock.now = clock.submitted_at + std::chrono::seconds{9};
    clock.pumping = true;
    const auto pumped = helper.value().pump(Milliseconds{0});
    clock.pumping = false;
    ASSERT_FALSE(pumped);
    EXPECT_EQ(pumped.error().code(), ErrorCode::ipc_consumer_rejected);
    EXPECT_EQ(clock.pump_reads, 1) << "returned before reaching the pull";
    EXPECT_EQ(held.frames_lost_retention, 90U);
    EXPECT_EQ(held.frames_unmatched, 0U);
    EXPECT_TRUE(held.awaiting_idr);

    // Resync: a non-IDR AU is discarded while awaiting an IDR, a recovery IDR
    // is accepted and clears awaiting_idr on the already-held report.
    const auto stream = read_file(fixture_path());
    const auto units = parse_annexb_units(stream);
    const auto next_ts = kTimestampBaseNs + 90 * kFramePeriodNs;
    const auto discarded = helper.value().submit(
        VideoAccessUnit{90, 190, next_ts, false, units[1].data});
    ASSERT_FALSE(discarded);
    EXPECT_EQ(discarded.error().code(), ErrorCode::ipc_consumer_rejected);
    EXPECT_TRUE(held.awaiting_idr);
    ASSERT_TRUE(helper.value().submit(VideoAccessUnit{90, 190, next_ts, true, units[0].data}));
    EXPECT_FALSE(held.awaiting_idr);
    EXPECT_EQ(held.frames_lost_retention, 90U);
}

// A decoder error that lands while the blocking pull is in flight must be the
// result of THAT pump, not of the next one, even when the same pull also
// crossed the retention bound (the loss stays visible in the counters).
TEST(ConsumerDecodeCorrelation, PumpPostPullDecoderErrorOutranksLossNotice) {
    PumpClock clock;
    auto helper = open_clocked(clock);
    ASSERT_TRUE(helper) << static_cast<int>(helper.error().code());
    submit_fixture(helper.value());
    if (::testing::Test::HasFatalFailure()) {
        return;
    }
    const DecodeReport& held = helper.value().report();

    clock.now = clock.submitted_at + std::chrono::seconds{4};
    clock.on_read = [&clock, &helper](int read) {
        if (read == 2) {
            clock.now = clock.submitted_at + std::chrono::seconds{9};
            DecodeHelperTestAccess::post_pipeline_error(helper.value());
        }
    };
    clock.pumping = true;
    const auto pumped = helper.value().pump(Milliseconds{10000});
    clock.pumping = false;
    ASSERT_FALSE(pumped);
    EXPECT_EQ(pumped.error().code(), ErrorCode::channel_decode_failed);
    EXPECT_EQ(held.frames_lost_retention, 90U);
    // Terminal: the next pump repeats the decode failure.
    const auto again = helper.value().pump(Milliseconds{0});
    ASSERT_FALSE(again);
    EXPECT_EQ(again.error().code(), ErrorCode::channel_decode_failed);
}

// Clean EOS stranding an accepted AU is loss, counted under end_of_stream and
// reported by exactly one failing pump (documented, intentional): the stream
// cannot recover, but "success, zero delivered" would be the silent loss of
// issue #76.
TEST(ConsumerDecodeCorrelation, PumpEosStrandedAuReportsEndOfStreamLossOnce) {
    PumpClock clock;
    auto helper = open_clocked(clock);
    ASSERT_TRUE(helper) << static_cast<int>(helper.error().code());
    const auto parameters = parameters_only_unit();
    ASSERT_FALSE(parameters.empty()) << "fixture grammar drift";
    const DecodeReport& held = helper.value().report();
    submit_idr_then_stranded(helper.value(), parameters);
    if (::testing::Test::HasFatalFailure()) {
        return;
    }
    ASSERT_TRUE(helper.value().end_of_stream());

    // The decoded IDR and the EOS reach the appsink on GStreamer's streaming
    // thread. Only pump()'s first pull blocks; the pump that delivers the
    // frame sees the EOS only if it is already queued behind it (under load it
    // often is not). That pump then succeeds with exactly the frame and no loss
    // counted, and the next blocking pump waits for the EOS itself (the pull
    // returns at EOS), so the notice comes from the first or the second pump,
    // never from neither and never twice.
    clock.pumping = true;
    auto pumped = helper.value().pump(Milliseconds{10000});
    if (pumped) {
        EXPECT_EQ(pumped.value(), 1U) << "a pump before EOS must have delivered the frame";
        EXPECT_EQ(held.frames_lost_eos, 0U) << "loss counted by a successful pump";
        pumped = helper.value().pump(Milliseconds{10000});
    }
    clock.pumping = false;
    ASSERT_FALSE(pumped);
    EXPECT_EQ(pumped.error().code(), ErrorCode::ipc_consumer_rejected);
    EXPECT_EQ(held.frames_lost_eos, 1U);
    EXPECT_EQ(held.frames_lost_retention, 0U);
    EXPECT_EQ(held.frames_lost_capacity, 0U);
    // The failing pump may already have delivered earlier output (documented).
    EXPECT_EQ(held.frames_delivered, 1U);
    const auto next = helper.value().pump(Milliseconds{0});
    ASSERT_TRUE(next);
    EXPECT_EQ(next.value(), 0U);
    EXPECT_EQ(held.frames_lost_eos, 1U);
}

// Ordering: an AU that already aged out before EOS is counted as expiry by the
// retention check that runs first; EOS then finds nothing stranded and must not
// count it a second time.
TEST(ConsumerDecodeCorrelation, PumpExpiryBeforeEosIsNotCountedAgainAsEosLoss) {
    PumpClock clock;
    auto helper = open_clocked(clock);
    ASSERT_TRUE(helper) << static_cast<int>(helper.error().code());
    const auto parameters = parameters_only_unit();
    ASSERT_FALSE(parameters.empty()) << "fixture grammar drift";
    const DecodeReport& held = helper.value().report();
    submit_idr_then_stranded(helper.value(), parameters);
    if (::testing::Test::HasFatalFailure()) {
        return;
    }
    ASSERT_TRUE(helper.value().end_of_stream());

    clock.now = clock.submitted_at + std::chrono::seconds{9};
    clock.pumping = true;
    const auto first = helper.value().pump(Milliseconds{10000});
    ASSERT_FALSE(first);
    EXPECT_EQ(first.error().code(), ErrorCode::ipc_consumer_rejected);
    EXPECT_EQ(held.frames_lost_retention, 2U);
    EXPECT_EQ(held.frames_lost_eos, 0U);
    const auto second = helper.value().pump(Milliseconds{10000});
    clock.pumping = false;
    EXPECT_TRUE(second) << "no second notice for the same AUs";
    EXPECT_EQ(held.frames_lost_retention, 2U);
    EXPECT_EQ(held.frames_lost_eos, 0U);
}

// ---- Issue #76: deliver what is inside the bound, count everything else ----

[[nodiscard]] aa::core::Result<DecodeHelper> open_clocked_counting(PumpClock& clock,
                                                                  std::vector<DecodedFrame>& out) {
    DecodeConfig config;
    config.caps = kPrimaryCaps;
    config.backend = DecodeBackend::software;
    config.on_frame = [&out](const DecodedFrame& frame) { out.push_back(frame); };
    return DecodeHelperTestAccess::open(std::move(config), [&clock] { return clock.read(); });
}

// Normal output just inside the boundary: every AU was accepted at the same
// instant and the clock stays 1 ns short of the retention bound for every
// read the pump makes, however long the real decoder takes. All 90 frames
// must be delivered with their exact metadata, and nothing counted lost.
TEST(ConsumerDecodeCorrelation, PumpOutputJustInsideRetentionIsDeliveredWithoutLoss) {
    PumpClock clock;
    std::vector<DecodedFrame> frames;
    auto helper = open_clocked_counting(clock, frames);
    ASSERT_TRUE(helper) << static_cast<int>(helper.error().code());
    submit_fixture(helper.value());
    if (::testing::Test::HasFatalFailure()) {
        return;
    }
    ASSERT_TRUE(helper.value().end_of_stream());
    const DecodeReport& held = helper.value().report();

    clock.now = clock.submitted_at + DecodeSessionState::kCorrelationRetention
        - std::chrono::nanoseconds{1};
    clock.pumping = true;
    for (int poll = 0; poll < 200 && frames.size() < 90U; ++poll) {
        const auto pumped = helper.value().pump(Milliseconds{100});
        ASSERT_TRUE(pumped) << "loss reported inside the bound, code "
                            << static_cast<int>(pumped.error().code());
    }
    clock.pumping = false;
    ASSERT_EQ(frames.size(), 90U);
    for (std::uint64_t i = 0; i < frames.size(); ++i) {
        EXPECT_EQ(frames[i].frame, i);
        EXPECT_EQ(frames[i].sequence, i + 100);
        EXPECT_EQ(frames[i].timestamp_ns, kTimestampBaseNs + i * kFramePeriodNs);
    }
    EXPECT_EQ(held.frames_delivered, 90U);
    EXPECT_EQ(held.frames_unmatched, 0U);
    EXPECT_EQ(held.frames_lost_retention, 0U);
    EXPECT_FALSE(held.awaiting_idr);
}

// First output after 5 s (the recorded #76 failure): no frame is delivered
// with expired metadata, the whole batch is counted once, the session arms
// the IDR resync, non-IDR AUs submitted while waiting are counted as
// discards, and a recovery IDR is delivered with its own metadata.
TEST(ConsumerDecodeCorrelation, PumpFirstOutputAfterRetentionCountsBatchThenRecoveryIdrDelivers) {
    PumpClock clock;
    std::vector<DecodedFrame> frames;
    auto helper = open_clocked_counting(clock, frames);
    ASSERT_TRUE(helper) << static_cast<int>(helper.error().code());
    submit_fixture(helper.value());
    if (::testing::Test::HasFatalFailure()) {
        return;
    }
    const DecodeReport& held = helper.value().report();

    // Entry inside the window, first pull returns 9 s after submission (the
    // recorded 9.248719339 s, rounded): its own AU is past the bound too.
    clock.now = clock.submitted_at + std::chrono::seconds{4};
    clock.on_read = [&clock](int read) {
        if (read == 2) {
            clock.now = clock.submitted_at + std::chrono::seconds{9};
        }
    };
    clock.pumping = true;
    const auto lost = helper.value().pump(Milliseconds{10000});
    clock.pumping = false;
    clock.on_read = nullptr;
    ASSERT_FALSE(lost) << "accepted frames disappeared behind a successful pump";
    EXPECT_EQ(lost.error().code(), ErrorCode::ipc_consumer_rejected);
    EXPECT_TRUE(frames.empty());
    EXPECT_EQ(held.frames_lost_retention, 90U);
    EXPECT_TRUE(held.awaiting_idr);

    const auto units = parse_annexb_units(read_file(fixture_path()));
    ASSERT_EQ(units.size(), 90U);
    const auto discard_ts = kTimestampBaseNs + 90 * kFramePeriodNs;
    for (std::uint64_t i = 0; i < 3; ++i) {
        const auto discarded = helper.value().submit(
            VideoAccessUnit{90 + i, 190 + i, discard_ts + i * kFramePeriodNs, false,
                            units[1 + i].data});
        ASSERT_FALSE(discarded);
        EXPECT_EQ(discarded.error().code(), ErrorCode::ipc_consumer_rejected);
    }
    EXPECT_EQ(held.frames_discarded_awaiting_idr, 3U);
    EXPECT_EQ(held.frames_lost_retention, 90U) << "discards are not retention loss";

    const auto recovery_ts = discard_ts + 3 * kFramePeriodNs;
    ASSERT_TRUE(helper.value().submit(VideoAccessUnit{93, 193, recovery_ts, true, units[0].data}));
    EXPECT_FALSE(held.awaiting_idr);
    ASSERT_TRUE(helper.value().end_of_stream());
    clock.pumping = true;
    for (int poll = 0; poll < 200 && frames.empty(); ++poll) {
        const auto pumped = helper.value().pump(Milliseconds{100});
        ASSERT_TRUE(pumped) << static_cast<int>(pumped.error().code());
    }
    clock.pumping = false;
    ASSERT_EQ(frames.size(), 1U);
    EXPECT_EQ(frames[0].frame, 93U);
    EXPECT_EQ(frames[0].sequence, 193U);
    EXPECT_EQ(frames[0].timestamp_ns, recovery_ts);
    // Every late pre-recovery output was released, never relabeled.
    EXPECT_EQ(held.frames_unmatched, 90U);
    EXPECT_EQ(held.frames_lost_retention, 90U);
}

// Partial late batch: the first 30 outputs arrive inside the window, then the
// clock jumps past it. Exactly the 60 undelivered AUs are counted lost, the
// delivered ones are not counted again, and delivered + lost covers every
// accepted AU.
TEST(ConsumerDecodeCorrelation, PumpPartialLateBatchCountsExactlyTheUndeliveredAus) {
    PumpClock clock;
    std::vector<DecodedFrame> frames;
    auto helper = open_clocked_counting(clock, frames);
    ASSERT_TRUE(helper) << static_cast<int>(helper.error().code());
    submit_fixture(helper.value());
    if (::testing::Test::HasFatalFailure()) {
        return;
    }
    ASSERT_TRUE(helper.value().end_of_stream());
    const DecodeReport& held = helper.value().report();

    clock.now = clock.submitted_at + std::chrono::seconds{1};
    clock.on_read = [&clock, &frames](int) {
        if (frames.size() >= 30U) {
            clock.now = clock.submitted_at + std::chrono::seconds{9};
        }
    };
    clock.pumping = true;
    bool reported = false;
    for (int poll = 0; poll < 200 && !reported; ++poll) {
        const auto pumped = helper.value().pump(Milliseconds{100});
        if (!pumped) {
            EXPECT_EQ(pumped.error().code(), ErrorCode::ipc_consumer_rejected);
            reported = true;
        }
    }
    ASSERT_TRUE(reported) << "late remainder vanished without a loss notice";
    for (int poll = 0; poll < 50; ++poll) {
        ASSERT_TRUE(helper.value().pump(Milliseconds{20})) << "one notice per episode";
    }
    clock.pumping = false;
    EXPECT_EQ(frames.size(), 30U);
    EXPECT_EQ(held.frames_delivered, 30U);
    EXPECT_EQ(held.frames_lost_retention, 60U);
    EXPECT_EQ(held.frames_delivered + held.frames_lost_retention, 90U);
    EXPECT_EQ(held.frames_lost_eos, 0U) << "expired AUs are not counted again at EOS";
    EXPECT_TRUE(held.awaiting_idr);
    for (std::uint64_t i = 0; i < frames.size(); ++i) {
        EXPECT_EQ(frames[i].timestamp_ns, kTimestampBaseNs + i * kFramePeriodNs);
    }
}

// Through-pump ordering (review P3 on #150): pump() must take the in-window
// correlation for the output in hand BEFORE the whole-set expiry check
// invalidates the rest. An older parameter-only AU (accepted, never output)
// is submitted at t, the 90 decodable AUs at t + 2 s. Pump entry is at 4 s;
// the first pull returns at exactly 5 s, so the older AU reaches the bound
// while the first younger output is 3 s old. That output must be delivered
// with its own metadata; the other 90 accepted AUs are lost and reported.
// Without the early correlation the frame is released as unmatched instead.
TEST(ConsumerDecodeCorrelation, PumpDeliversYoungerOutputWhenOlderAuExpiresInSamePull) {
    PumpClock clock;
    std::vector<DecodedFrame> frames;
    auto helper = open_clocked_counting(clock, frames);
    ASSERT_TRUE(helper) << static_cast<int>(helper.error().code());
    const auto parameters = parameters_only_unit();
    ASSERT_FALSE(parameters.empty()) << "fixture grammar drift";
    ASSERT_TRUE(helper.value().submit(VideoAccessUnit{0, 100, kTimestampBaseNs, true, parameters}));

    clock.now = clock.submitted_at + std::chrono::seconds{2};
    const auto units = parse_annexb_units(read_file(fixture_path()));
    ASSERT_EQ(units.size(), 90U) << "fixture grammar drift";
    for (std::uint64_t i = 0; i < units.size(); ++i) {
        const auto submitted = helper.value().submit(VideoAccessUnit{
            i + 1, i + 101, kTimestampBaseNs + (i + 1) * kFramePeriodNs, units[i].idr,
            units[i].data});
        ASSERT_TRUE(submitted) << i << ": " << static_cast<int>(submitted.error().code());
    }
    ASSERT_TRUE(helper.value().end_of_stream());
    const DecodeReport& held = helper.value().report();

    clock.now = clock.submitted_at + std::chrono::seconds{4};
    clock.on_read = [&clock](int read) {
        if (read == 2) { // first read = pump-entry check, second = pull return
            clock.now = clock.submitted_at + DecodeSessionState::kCorrelationRetention;
        }
    };
    clock.pumping = true;
    const auto pumped = helper.value().pump(Milliseconds{10000});
    clock.pumping = false;
    clock.on_read = nullptr;
    ASSERT_FALSE(pumped) << "older AU expired without a loss notice";
    EXPECT_EQ(pumped.error().code(), ErrorCode::ipc_consumer_rejected);
    ASSERT_EQ(frames.size(), 1U) << "in-window younger output was not delivered";
    EXPECT_EQ(frames[0].frame, 1U);
    EXPECT_EQ(frames[0].sequence, 101U);
    EXPECT_EQ(frames[0].timestamp_ns, kTimestampBaseNs + kFramePeriodNs);
    EXPECT_EQ(held.frames_delivered, 1U);
    EXPECT_EQ(held.frames_unmatched, 0U);
    EXPECT_EQ(held.frames_lost_retention, 90U) << "91 accepted, 1 delivered";
    EXPECT_TRUE(held.awaiting_idr);
}

// State level, exact boundary: an output whose own AU is inside its window is
// correlated even when an OLDER AU (never output by the decoder) expires the
// rest of the set in the same check; an output past its own window is not.
TEST(ConsumerDecodeCorrelation, InWindowOutputSurvivesOlderExpiryButLateOutputDoesNot) {
    using Clock = DecodeSessionState::Clock;
    const Clock::time_point t0{};
    DecodeSessionState state;
    const std::uint64_t ts_hole = kTimestampBaseNs;
    const std::uint64_t ts_in = ts_hole + kFramePeriodNs;
    const std::uint64_t ts_rest = ts_in + kFramePeriodNs;
    const auto record = [&state](std::uint64_t frame, std::uint64_t ts, Clock::time_point at) {
        ASSERT_TRUE(state.admit_submission(FeedLoad{0, 64}, ts, frame == 0, at));
        state.accept_timestamp(ts);
        state.record_correlation(frame, frame + 10, ts, at);
    };
    record(0, ts_hole, t0);
    record(1, ts_in, t0 + std::chrono::seconds{1});
    record(2, ts_rest, t0 + std::chrono::seconds{2});

    const auto bound = t0 + DecodeSessionState::kCorrelationRetention;
    const auto in = state.take_in_window_correlation(ts_in, bound);
    ASSERT_TRUE(in.has_value());
    EXPECT_EQ(in->frame, 1U);
    EXPECT_EQ(in->sequence, 11U);
    EXPECT_EQ(in->timestamp_ns, ts_in);
    const auto notice = state.check_pump(bound);
    ASSERT_FALSE(notice);
    EXPECT_EQ(notice.error().code(), ErrorCode::ipc_consumer_rejected);
    EXPECT_EQ(state.frames_lost_retention, 2U) << "hole + undelivered rest, not the delivered one";
    EXPECT_TRUE(state.awaiting_idr);

    // Exactly at its own bound an output is late: no metadata, nothing extended.
    DecodeSessionState late;
    ASSERT_TRUE(late.admit_submission(FeedLoad{0, 64}, ts_hole, true, t0));
    late.accept_timestamp(ts_hole);
    late.record_correlation(0, 10, ts_hole, t0);
    EXPECT_FALSE(late.take_in_window_correlation(ts_hole, bound).has_value());
    EXPECT_TRUE(late.take_in_window_correlation(ts_hole, bound - std::chrono::nanoseconds{1})
                    .has_value());
}

// Close strands accepted AUs (teardown or a mid-stream decoder replacement):
// they are counted in frames_lost_close and the report stays readable.
TEST(ConsumerDecodeCorrelation, CloseCountsStrandedAcceptedAus) {
    PumpClock clock;
    auto helper = open_clocked(clock);
    ASSERT_TRUE(helper) << static_cast<int>(helper.error().code());
    submit_fixture(helper.value());
    if (::testing::Test::HasFatalFailure()) {
        return;
    }
    const DecodeReport& held = helper.value().report();
    EXPECT_EQ(held.frames_lost_close, 0U);
    helper.value().close();
    EXPECT_EQ(helper.value().report().frames_lost_close, 90U);
    EXPECT_EQ(held.frames_lost_retention, 0U);
    helper.value().close();
    EXPECT_EQ(helper.value().report().frames_lost_close, 90U) << "idempotent";
}

TEST(ConsumerDecodeCorrelation, SubmitExpiryNoticeSurvivesRecoveryIdr) {
    const DecodeSessionState::Clock::time_point t0{};
    DecodeSessionState state;
    state.accept_timestamp(kTimestampBaseNs);
    state.record_correlation(1, 10, kTimestampBaseNs, t0);
    const auto boundary = t0 + DecodeSessionState::kCorrelationRetention;
    EXPECT_TRUE(state.check_pump(boundary - std::chrono::nanoseconds{1}));
    EXPECT_EQ(state.pending_count(), 1U);
    const auto recovery_pts = kTimestampBaseNs + kFramePeriodNs;
    ASSERT_TRUE(state.admit_submission(FeedLoad{0, 64}, recovery_pts, true, boundary));
    state.accept_timestamp(recovery_pts);
    state.record_correlation(2, 20, recovery_pts, boundary);
    EXPECT_FALSE(state.awaiting_idr);
    const auto notice = state.check_pump(boundary);
    ASSERT_FALSE(notice);
    EXPECT_EQ(notice.error().code(), ErrorCode::ipc_consumer_rejected);
    EXPECT_EQ(state.frames_lost_retention, 1U);
    EXPECT_FALSE(state.take_correlation(kTimestampBaseNs));
    const auto recovered = state.take_correlation(recovery_pts);
    ASSERT_TRUE(recovered);
    EXPECT_EQ(recovered->frame, 2U);
    EXPECT_EQ(recovered->sequence, 20U);
    EXPECT_EQ(recovered->timestamp_ns, recovery_pts);
    EXPECT_TRUE(state.check_pump(boundary));
    EXPECT_EQ(state.frames_lost_retention, 1U);
}

TEST(ConsumerDecodeCorrelation, CapacityAndEosLossHaveSeparateAccounting) {
    const DecodeSessionState::Clock::time_point now{};
    DecodeSessionState state;
    for (std::size_t i = 0; i < DecodeSessionState::kMaxPendingCorrelations; ++i) {
        const auto ts = kTimestampBaseNs + i * kFramePeriodNs;
        ASSERT_TRUE(state.admit_submission(FeedLoad{0, 64}, ts, i == 0, now));
        state.accept_timestamp(ts);
        state.record_correlation(i, i, ts, now);
    }
    const auto recovery_pts = kTimestampBaseNs
        + DecodeSessionState::kMaxPendingCorrelations * kFramePeriodNs;
    ASSERT_TRUE(state.admit_submission(FeedLoad{0, 64}, recovery_pts, true, now));
    state.accept_timestamp(recovery_pts);
    state.record_correlation(900, 901, recovery_pts, now);
    const auto capacity_notice = state.check_pump(now);
    ASSERT_FALSE(capacity_notice);
    EXPECT_EQ(capacity_notice.error().code(), ErrorCode::ipc_consumer_rejected);
    EXPECT_EQ(state.frames_lost_capacity, DecodeSessionState::kMaxPendingCorrelations);
    EXPECT_EQ(state.frames_lost_retention, 0U);
    EXPECT_EQ(state.pending_count(), 1U);
    state.finish_correlations();
    const auto eos_notice = state.check_pump(now);
    ASSERT_FALSE(eos_notice);
    EXPECT_EQ(eos_notice.error().code(), ErrorCode::ipc_consumer_rejected);
    EXPECT_EQ(state.frames_lost_eos, 1U);
    state.finish_correlations();
    EXPECT_TRUE(state.check_pump(now));
    EXPECT_EQ(state.frames_lost_eos, 1U);
}

TEST(ConsumerDecodeCorrelation, DroppedAuExpiresAndRequiresIdr) {
    using Clock = DecodeSessionState::Clock;
    const Clock::time_point submitted_at{};
    DecodeSessionState state;

    // Two AUs admitted at the fixed clock; the first output arrives (its
    // mapping is taken), the second is dropped inside the decoder and never
    // produces an output.
    const std::uint64_t ts_dropped = kTimestampBaseNs + kFramePeriodNs;
    ASSERT_TRUE(state.admit_submission(FeedLoad{0, 64}, kTimestampBaseNs, true, submitted_at));
    state.accept_timestamp(kTimestampBaseNs);
    state.record_correlation(1, 1, kTimestampBaseNs, submitted_at);
    ASSERT_TRUE(state.admit_submission(FeedLoad{0, 64}, ts_dropped, false, submitted_at));
    state.accept_timestamp(ts_dropped);
    state.record_correlation(2, 2, ts_dropped, submitted_at);
    ASSERT_TRUE(state.take_correlation(kTimestampBaseNs).has_value());
    ASSERT_EQ(state.pending_count(), 1U);

    // Before the retention bound the dropped AU's mapping still exists and a
    // no-op expiry evaluation leaves everything in place.
    const Clock::time_point just_before =
        submitted_at + DecodeSessionState::kCorrelationRetention - std::chrono::nanoseconds{1};
    EXPECT_NE(state.find_correlation(ts_dropped), nullptr);
    state.expire_stale_correlations(just_before);
    EXPECT_EQ(state.pending_count(), 1U);
    EXPECT_FALSE(state.awaiting_idr);

    // Exactly at the bound the ENTIRE outstanding set is sacrificed and the
    // session arms an IDR resync.
    const Clock::time_point at_bound = submitted_at + DecodeSessionState::kCorrelationRetention;
    state.expire_stale_correlations(at_bound);
    EXPECT_EQ(state.pending_count(), 0U);
    EXPECT_TRUE(state.awaiting_idr);

    // While resyncing, a non-IDR AU is discarded: ipc_consumer_rejected, not a
    // retryable queue-full.
    const auto rejected =
        state.admit_submission(FeedLoad{0, 64}, ts_dropped + kFramePeriodNs, false, at_bound);
    ASSERT_FALSE(rejected);
    EXPECT_EQ(rejected.error().code(), ErrorCode::ipc_consumer_rejected);
}

TEST(ConsumerDecodeCorrelation, PendingCapacityDoesNotBlockRecoveryIdr) {
    using Clock = DecodeSessionState::Clock;
    const Clock::time_point now{};
    DecodeSessionState state;

    // 512 tiny AUs with no outputs at a fixed clock fill the pending set.
    const std::size_t cap = DecodeSessionState::kMaxPendingCorrelations;
    for (std::size_t i = 0; i < cap; ++i) {
        const std::uint64_t frame = static_cast<std::uint64_t>(i);
        const std::uint64_t timestamp_ns = kTimestampBaseNs + frame * kFramePeriodNs;
        ASSERT_TRUE(state.admit_submission(FeedLoad{0, 64}, timestamp_ns, i == 0, now)) << i;
        state.accept_timestamp(timestamp_ns);
        state.record_correlation(frame, 3 * frame + 1, timestamp_ns, now);
    }
    ASSERT_EQ(state.pending_count(), cap);

    // The next non-IDR meets a saturated set: the whole set is invalidated
    // first (submit() can never wedge on a permanently full map), then the AU
    // is discarded as a resync rejection.
    const std::uint64_t frame_next = static_cast<std::uint64_t>(cap);
    const std::uint64_t ts_next = kTimestampBaseNs + frame_next * kFramePeriodNs;
    const auto rejected = state.admit_submission(FeedLoad{0, 64}, ts_next, false, now);
    ASSERT_FALSE(rejected);
    EXPECT_EQ(rejected.error().code(), ErrorCode::ipc_consumer_rejected);
    EXPECT_TRUE(state.awaiting_idr);
    EXPECT_EQ(state.pending_count(), 0U);

    // A valid newer IDR is not blocked by the resync: still subject to the
    // timestamp + byte admission, accepted, and leaves exactly its own single
    // pending entry with the resync cleared.
    const std::uint64_t frame_recovery = frame_next + 1;
    const std::uint64_t ts_recovery = kTimestampBaseNs + frame_recovery * kFramePeriodNs;
    const auto recovered =
        state.admit_submission(FeedLoad{0, 64}, ts_recovery, true, now);
    ASSERT_TRUE(recovered) << static_cast<int>(recovered.error().code());
    state.accept_timestamp(ts_recovery);
    state.record_correlation(frame_recovery, 3 * frame_recovery + 1, ts_recovery, now);
    EXPECT_EQ(state.pending_count(), 1U);
    EXPECT_FALSE(state.awaiting_idr);
    EXPECT_NE(state.find_correlation(ts_recovery), nullptr);
}

TEST(ConsumerDecodeCorrelation, InvalidTimestampAtCapacityIsSideEffectFree) {
    using Clock = DecodeSessionState::Clock;
    const Clock::time_point now{};
    DecodeSessionState state;

    // Fill the pending set to the 512-entry cap with valid, recorded AUs.
    const std::size_t cap = DecodeSessionState::kMaxPendingCorrelations;
    for (std::size_t i = 0; i < cap; ++i) {
        const std::uint64_t frame = static_cast<std::uint64_t>(i);
        const std::uint64_t timestamp_ns = kTimestampBaseNs + frame * kFramePeriodNs;
        ASSERT_TRUE(state.admit_submission(FeedLoad{0, 64}, timestamp_ns, i == 0, now)) << i;
        state.accept_timestamp(timestamp_ns);
        state.record_correlation(frame, 3 * frame + 1, timestamp_ns, now);
    }
    ASSERT_EQ(state.pending_count(), cap);
    const std::uint64_t last = kTimestampBaseNs + (cap - 1) * kFramePeriodNs;

    // Rejected INVALID AUs at the cap are side-effect free (re-review P2): a
    // duplicate, a regressing and the sentinel timestamp must NOT clear the
    // valid pending mappings and must NOT arm the IDR resync.
    const std::uint64_t invalids[] = {last, kTimestampBaseNs, DecodeSessionState::kClockTimeNone};
    for (const std::uint64_t invalid : invalids) {
        const auto rejected = state.admit_submission(FeedLoad{0, 64}, invalid, true, now);
        ASSERT_FALSE(rejected) << invalid;
        EXPECT_EQ(rejected.error().code(), ErrorCode::invalid_argument) << invalid;
        EXPECT_EQ(state.pending_count(), cap) << invalid;
        EXPECT_FALSE(state.awaiting_idr) << invalid;
        EXPECT_NE(state.find_correlation(kTimestampBaseNs), nullptr) << invalid;
        EXPECT_NE(state.find_correlation(last), nullptr) << invalid;
    }
    const auto* oldest = state.find_correlation(kTimestampBaseNs);
    ASSERT_NE(oldest, nullptr);
    EXPECT_EQ(oldest->frame, 0U);
    EXPECT_EQ(oldest->sequence, 1U);

    // Normal capacity recovery remains functional after the rejected
    // attempts: a VALID newer byte-admissible AU at the cap still invalidates
    // the set and resyncs (non-IDR discarded, recovery IDR admitted).
    const std::uint64_t ts_next = last + kFramePeriodNs;
    const auto discarded = state.admit_submission(FeedLoad{0, 64}, ts_next, false, now);
    ASSERT_FALSE(discarded);
    EXPECT_EQ(discarded.error().code(), ErrorCode::ipc_consumer_rejected);
    EXPECT_TRUE(state.awaiting_idr);
    EXPECT_EQ(state.pending_count(), 0U);
    const std::uint64_t ts_recovery = ts_next + kFramePeriodNs;
    const auto recovered = state.admit_submission(FeedLoad{0, 64}, ts_recovery, true, now);
    ASSERT_TRUE(recovered) << static_cast<int>(recovered.error().code());
    state.accept_timestamp(ts_recovery);
    state.record_correlation(cap + 2, 3 * (cap + 2) + 1, ts_recovery, now);
    EXPECT_EQ(state.pending_count(), 1U);
    EXPECT_FALSE(state.awaiting_idr);
}

TEST(ConsumerDecodeCorrelation, LateOutputCannotAcquireRecoveryMetadata) {
    using Clock = DecodeSessionState::Clock;
    const Clock::time_point t0{};
    DecodeSessionState state;

    // Pre-recovery AU recorded, then the set is invalidated at the retention
    // bound and a recovery IDR admitted and recorded.
    const std::uint64_t ts_old = kTimestampBaseNs;
    ASSERT_TRUE(state.admit_submission(FeedLoad{0, 64}, ts_old, true, t0));
    state.accept_timestamp(ts_old);
    state.record_correlation(7, 11, ts_old, t0);
    const Clock::time_point stale = t0 + DecodeSessionState::kCorrelationRetention;
    state.expire_stale_correlations(stale);
    ASSERT_TRUE(state.awaiting_idr);

    const std::uint64_t ts_recovery = ts_old + kFramePeriodNs;
    ASSERT_TRUE(state.admit_submission(FeedLoad{0, 64}, ts_recovery, true, stale));
    state.accept_timestamp(ts_recovery);
    state.record_correlation(8, 12, ts_recovery, stale);

    // A late pre-recovery output finds no mapping: no metadata is handed out.
    EXPECT_EQ(state.find_correlation(ts_old), nullptr);
    EXPECT_FALSE(state.take_correlation(ts_old).has_value());

    // The recovery output acquires EXACTLY its own frame/sequence/timestamp.
    const auto meta = state.take_correlation(ts_recovery);
    ASSERT_TRUE(meta.has_value());
    EXPECT_EQ(meta->frame, 8U);
    EXPECT_EQ(meta->sequence, 12U);
    EXPECT_EQ(meta->timestamp_ns, ts_recovery);
    EXPECT_EQ(state.pending_count(), 0U);
}

TEST(ConsumerDecodeCorrelation, NormalIdrPreservesOutstandingCorrelations) {
    using Clock = DecodeSessionState::Clock;
    const Clock::time_point now{};
    DecodeSessionState state;

    // IDR, P frame, then an ordinary IDR while NOT recovering.
    const std::uint64_t ts_first = kTimestampBaseNs;
    const std::uint64_t ts_middle = kTimestampBaseNs + kFramePeriodNs;
    const std::uint64_t ts_idr = kTimestampBaseNs + 2 * kFramePeriodNs;
    ASSERT_TRUE(state.admit_submission(FeedLoad{0, 64}, ts_first, true, now));
    state.accept_timestamp(ts_first);
    state.record_correlation(1, 1, ts_first, now);
    ASSERT_TRUE(state.admit_submission(FeedLoad{0, 64}, ts_middle, false, now));
    state.accept_timestamp(ts_middle);
    state.record_correlation(2, 2, ts_middle, now);
    ASSERT_TRUE(state.admit_submission(FeedLoad{0, 64}, ts_idr, true, now));
    state.accept_timestamp(ts_idr);
    state.record_correlation(3, 3, ts_idr, now);

    // An ordinary IDR never invalidates: the prior mappings remain deliverable
    // with their own metadata.
    EXPECT_FALSE(state.awaiting_idr);
    ASSERT_EQ(state.pending_count(), 3U);
    const auto first = state.take_correlation(ts_first);
    ASSERT_TRUE(first.has_value());
    EXPECT_EQ(first->frame, 1U);
    EXPECT_EQ(first->sequence, 1U);
    EXPECT_EQ(first->timestamp_ns, ts_first);
    const auto middle = state.take_correlation(ts_middle);
    ASSERT_TRUE(middle.has_value());
    EXPECT_EQ(middle->frame, 2U);
    EXPECT_EQ(middle->sequence, 2U);
    EXPECT_EQ(middle->timestamp_ns, ts_middle);
}

TEST(ConsumerDecodeCorrelation, RejectedRecoveryIdrPreservesResyncState) {
    using Clock = DecodeSessionState::Clock;
    const Clock::time_point t0{};
    DecodeSessionState state;

    ASSERT_TRUE(state.admit_submission(FeedLoad{0, 64}, kTimestampBaseNs, true, t0));
    state.accept_timestamp(kTimestampBaseNs);
    state.record_correlation(1, 1, kTimestampBaseNs, t0);
    const Clock::time_point stale = t0 + DecodeSessionState::kCorrelationRetention;
    state.expire_stale_correlations(stale);
    ASSERT_TRUE(state.awaiting_idr);

    // An oversized recovery IDR is byte-rejected with the retryable
    // ipc_queue_full (timestamp contract passed; it may retry after a drain).
    const std::uint64_t ts_recovery = kTimestampBaseNs + kFramePeriodNs;
    const std::size_t oversized =
        static_cast<std::size_t>(DecodeSessionState::kMaxFeedBacklogBytes) + 1U;
    const auto rejected = state.admit_submission(FeedLoad{0, oversized}, ts_recovery, true, stale);
    ASSERT_FALSE(rejected);
    EXPECT_EQ(rejected.error().code(), ErrorCode::ipc_queue_full);

    // The rejection preserves the resync state: awaiting_idr stays armed and
    // the timestamp high-water mark is untouched (no reset at IDR recovery).
    EXPECT_TRUE(state.awaiting_idr);
    ASSERT_TRUE(state.last_accepted_timestamp_ns.has_value());
    EXPECT_EQ(*state.last_accepted_timestamp_ns, kTimestampBaseNs);
    EXPECT_EQ(state.pending_count(), 0U);
}

namespace {

// Shared terminal-latch scenario: open forced-software, feed garbage until
// the asynchronous decoder failure surfaces once, and report the code of that
// FIRST observed failure. Subsequent operations are expected to be latched.
std::optional<ErrorCode> surface_first_runtime_failure(DecodeHelper& helper,
                                                       std::uint64_t& callbacks) {
    const std::vector<std::uint8_t> garbage{'N', 'O', 'T', '_', 'A', '_', 'V'};
    std::optional<ErrorCode> first;
    auto submitted = helper.submit(VideoAccessUnit{0, 0, kTimestampBaseNs, true, garbage});
    if (!submitted) {
        first = submitted.error().code();
    }
    if (!first.has_value()) {
        // The parser buffers undecodable trailing bytes silently; the EOS
        // flush is what forces the decoder error onto the bus (the existing
        // malformed scenario's mechanism).
        auto eos = helper.end_of_stream();
        if (!eos) {
            first = eos.error().code();
        }
    }
    for (int i = 0; i < 25 && !first.has_value(); ++i) {
        auto pumped = helper.pump(aa::core::Milliseconds{20});
        if (!pumped) {
            first = pumped.error().code();
        }
    }
    (void)callbacks;
    return first;
}

} // namespace

TEST(ConsumerDecodeRuntime, TerminalFailureRemainsLatched) {
    // The private production state: first latch wins and the session reports
    // terminal from then on.
    DecodeSessionState state;
    state.record_correlation(7, 1, 100, DecodeSessionState::Clock::now());
    state.latch_terminal(ErrorCode::channel_decode_failed);
    ASSERT_TRUE(state.terminal());
    EXPECT_EQ(state.terminal_error.value(), ErrorCode::channel_decode_failed);
    state.latch_terminal(ErrorCode::channel_caps_unsupported);
    EXPECT_EQ(state.terminal_error.value(), ErrorCode::channel_decode_failed);

    // Public path (the forced-software malformed scenario, extended): after
    // the first observed decoder error every active-session operation returns
    // the latched error - no feeding, no pulling, no recovery IDRs.
    DecodeConfig config;
    config.caps = kPrimaryCaps;
    config.backend = DecodeBackend::software;
    std::uint64_t callbacks = 0;
    config.on_frame = [&](const auto&) { ++callbacks; };
    auto helper = DecodeHelper::open(std::move(config));
    if (!helper) {
        GTEST_SKIP() << "no software decoder available on this host";
    }
    const auto first = surface_first_runtime_failure(helper.value(), callbacks);
    ASSERT_TRUE(first.has_value());
    EXPECT_EQ(*first, ErrorCode::channel_decode_failed);

    const std::vector<std::uint8_t> idr{0x00, 0x00, 0x00, 0x01, 0x65};
    const auto recovery = helper.value().submit(VideoAccessUnit{1, 1, kTimestampBaseNs + 33333333LL, true, idr});
    ASSERT_FALSE(recovery);
    EXPECT_EQ(recovery.error().code(), ErrorCode::channel_decode_failed);
    auto pumped = helper.value().pump(aa::core::Milliseconds{0});
    ASSERT_FALSE(pumped);
    EXPECT_EQ(pumped.error().code(), ErrorCode::channel_decode_failed);
    auto eos = helper.value().end_of_stream();
    ASSERT_FALSE(eos);
    EXPECT_EQ(eos.error().code(), ErrorCode::channel_decode_failed);
    EXPECT_EQ(callbacks, 0U);

    helper.value().close();
    helper.value().close();
}

TEST(ConsumerDecodeRuntime, TerminalFailureSuppressesCallbacks) {
    DecodeConfig config;
    config.caps = kPrimaryCaps;
    config.backend = DecodeBackend::software;
    std::uint64_t callbacks = 0;
    config.on_frame = [&](const auto&) { ++callbacks; };
    auto helper = DecodeHelper::open(std::move(config));
    if (!helper) {
        GTEST_SKIP() << "no software decoder available on this host";
    }
    const auto first = surface_first_runtime_failure(helper.value(), callbacks);
    ASSERT_TRUE(first.has_value());

    const std::vector<std::uint8_t> idr{0x00, 0x00, 0x00, 0x01, 0x65};
    (void)helper.value().submit(VideoAccessUnit{2, 2, kTimestampBaseNs + 66666666LL, true, idr});
    (void)helper.value().pump(aa::core::Milliseconds{50});
    EXPECT_EQ(callbacks, 0U);
    helper.value().close();
}

TEST(ConsumerDecodeRuntime, DimensionMismatchLatchesCapsUnsupported) {
    DecodeConfig config;
    config.caps = kFallbackCaps;
    config.backend = DecodeBackend::software;
    std::uint64_t callbacks = 0;
    config.on_frame = [&](const auto&) { ++callbacks; };
    auto helper = DecodeHelper::open(std::move(config));
    if (!helper) {
        GTEST_SKIP() << "no software decoder available on this host";
    }
    const auto stream = read_file(fixture_path());
    ASSERT_FALSE(stream.empty());
    const auto units = parse_annexb_units(stream);
    ASSERT_FALSE(units.empty());

    std::optional<ErrorCode> first;
    std::uint64_t frame = 0;
    std::uint64_t sequence = 0;
    for (std::size_t i = 0; i < units.size() && !first.has_value(); ++i) {
        const std::uint64_t timestamp_ns = kTimestampBaseNs + i * 33'333'333ULL;
        auto submitted = helper.value().submit(
            VideoAccessUnit{frame, sequence, timestamp_ns, units[i].idr, units[i].data});
        if (!submitted) {
            first = submitted.error().code();
            break;
        }
        ++frame;
        ++sequence;
        auto pumped = helper.value().pump(aa::core::Milliseconds{200});
        if (!pumped) {
            first = pumped.error().code();
        }
    }
    ASSERT_TRUE(first.has_value());
    EXPECT_EQ(*first, ErrorCode::channel_caps_unsupported);

    const std::vector<std::uint8_t> idr{0x00, 0x00, 0x00, 0x01, 0x65};
    auto again = helper.value().submit(
        VideoAccessUnit{frame + 1, sequence + 1, kTimestampBaseNs + 999'999'999ULL, true, idr});
    ASSERT_FALSE(again);
    EXPECT_EQ(again.error().code(), ErrorCode::channel_caps_unsupported);
    auto eos = helper.value().end_of_stream();
    ASSERT_FALSE(eos);
    EXPECT_EQ(eos.error().code(), ErrorCode::channel_caps_unsupported);
    auto pumped = helper.value().pump(aa::core::Milliseconds{0});
    ASSERT_FALSE(pumped);
    EXPECT_EQ(pumped.error().code(), ErrorCode::channel_caps_unsupported);
    EXPECT_EQ(callbacks, 0U);
    helper.value().close();
}

TEST(ConsumerDecodeTiming, ObserverMissingDuplicateAndStale) {
    using Clock = DecodeArrivalObserver::Clock;
    const Clock::time_point start{};
    const auto arrived = start + std::chrono::milliseconds{10};
    DecodeArrivalObserver observer;
    EXPECT_FALSE(observer.take(1, start, arrived));
    observer.observe(DecodeSessionState::kClockTimeNone, arrived);
    EXPECT_FALSE(observer.take(DecodeSessionState::kClockTimeNone, start, arrived));
    observer.observe(1, arrived);
    EXPECT_EQ(observer.take(1, start, arrived), arrived);
    EXPECT_FALSE(observer.take(1, start, arrived));
    observer.observe(1, arrived + std::chrono::milliseconds{1});
    EXPECT_FALSE(observer.take(1, start, arrived + std::chrono::milliseconds{2}));
    observer.observe(2, arrived);
    observer.observe(2, arrived + std::chrono::milliseconds{1});
    EXPECT_FALSE(observer.take(2, start, arrived + std::chrono::milliseconds{2}));
    observer.observe(3, arrived);
    EXPECT_FALSE(observer.take(3, start, arrived + DecodeArrivalObserver::kRetention));
    observer.observe(4, arrived);
    EXPECT_EQ(observer.take(4, start, arrived + DecodeArrivalObserver::kRetention
                           - std::chrono::nanoseconds{1}), arrived);
    observer.clear();
    observer.observe(5, arrived);
    observer.clear();
    EXPECT_FALSE(observer.take(5, start, arrived));
}

TEST(ConsumerDecodeTiming, ObserverCapacityEvictsOldestArrivalNotLowestPts) {
    using Clock = DecodeArrivalObserver::Clock;
    const Clock::time_point start{};
    DecodeArrivalObserver observer;
    for (std::size_t i = 0; i < DecodeArrivalObserver::kCapacity; ++i) {
        observer.observe(10'000U - i, start + std::chrono::nanoseconds{i});
    }
    const auto pulled = start + std::chrono::milliseconds{1};
    observer.observe(0, pulled);
    EXPECT_FALSE(observer.take(10'000, start, pulled));
    for (std::size_t i = 1; i < DecodeArrivalObserver::kCapacity; ++i) {
        EXPECT_EQ(observer.take(10'000U - i, start, pulled),
                  start + std::chrono::nanoseconds{i});
    }
    EXPECT_EQ(observer.take(0, start, pulled), pulled);
}

TEST(ConsumerDecodeTiming, ArrivalMayPrecedeOrFollowPushReturn) {
    using Clock = DecodeArrivalObserver::Clock;
    const Clock::time_point submitted{};
    const auto pushed = submitted + std::chrono::milliseconds{20};
    const auto pulled = submitted + std::chrono::milliseconds{40};
    for (const auto arrival : {pushed - std::chrono::milliseconds{10},
                               pushed + std::chrono::milliseconds{10}}) {
        DecodeArrivalObserver observer;
        DecodeSessionState session;
        observer.observe(123, arrival);
        session.record_correlation(7, 9, 123, submitted, pushed);
        const auto meta = session.take_correlation(123);
        ASSERT_TRUE(meta);
        EXPECT_EQ(meta->submitted_at, submitted);
        EXPECT_EQ(meta->push_returned_at, pushed);
        EXPECT_EQ(observer.take(123, meta->submitted_at, pulled), arrival);
    }
    DecodeArrivalObserver observer;
    observer.observe(1, submitted - std::chrono::nanoseconds{1});
    EXPECT_FALSE(observer.take(1, submitted, pulled));
    observer.observe(2, pulled + std::chrono::nanoseconds{1});
    EXPECT_FALSE(observer.take(2, submitted, pulled));
    DecodeSessionState legacy;
    legacy.record_correlation(1, 2, 3, submitted);
    EXPECT_FALSE(legacy.take_correlation(3)->push_returned_at);
}

TEST(ConsumerDecodeTiming, SerializationPreservesEndpointsAndMissingEvidence) {
    DecodeCompletion event{1, 2, 3, 4, 5, 6};
    const auto missing = decode_completion_json(event);
    EXPECT_NE(missing.find("\"submitted_ns\":5,\"completed_ns\":6"), std::string::npos);
    EXPECT_NE(missing.find("\"sink_pad_observed_arrival_ns\":null"), std::string::npos);
    EXPECT_NE(missing.find("\"push_returned_ns\":null"), std::string::npos);
    event.push_returned_ns = 9;
    event.sink_pad_observed_arrival_ns = 8;
    event.pull_returned_ns = 10;
    event.map_copy_started_ns = 11;
    const auto present = decode_completion_json(event);
    EXPECT_NE(present.find("\"sink_pad_observed_arrival_ns\":8"), std::string::npos);
    EXPECT_NE(present.find("\"push_returned_ns\":9"), std::string::npos);
    EXPECT_NE(present.find("\"pull_returned_ns\":10"), std::string::npos);
    EXPECT_NE(present.find("\"map_copy_started_ns\":11"), std::string::npos);
}

namespace {

struct ArrivalPipeline final {
    DecodeArrivalObserver observer;
    GstElement* pipeline{};
    GstElement* source{};
    GstElement* sink{};
    GstPad* pad{};
    gulong probe{};

    ~ArrivalPipeline() {
        if (pipeline != nullptr) {
            gst_element_set_state(pipeline, GST_STATE_NULL);
        }
        if (pad != nullptr) {
            gst_pad_remove_probe(pad, probe);
            gst_object_unref(pad);
        }
        if (source != nullptr) {
            gst_object_unref(source);
        }
        if (sink != nullptr) {
            gst_object_unref(sink);
        }
        if (pipeline != nullptr) {
            gst_object_unref(pipeline);
        }
    }

    void open(const char* description) {
        gst_init(nullptr, nullptr);
        pipeline = gst_parse_launch(description, nullptr);
        ASSERT_NE(pipeline, nullptr);
        source = gst_bin_get_by_name(GST_BIN(pipeline), "src");
        sink = gst_bin_get_by_name(GST_BIN(pipeline), "sink");
        ASSERT_NE(source, nullptr);
        ASSERT_NE(sink, nullptr);
        pad = gst_element_get_static_pad(sink, "sink");
        ASSERT_NE(pad, nullptr);
        probe = gst_pad_add_probe(pad, kDecodeArrivalProbeTypes,
                                 observe_decode_arrival, &observer, nullptr);
        ASSERT_NE(probe, 0U);
        ASSERT_NE(gst_element_set_state(pipeline, GST_STATE_PLAYING), GST_STATE_CHANGE_FAILURE);
    }
};

} // namespace

TEST(ConsumerDecodeTiming, RealSinkPadSeparatesPreArrivalDelayFromDelayedPull) {
    using Clock = DecodeArrivalObserver::Clock;
    for (const bool delay_consumption : {false, true}) {
        ArrivalPipeline pipeline;
        pipeline.open("appsrc name=src format=time ! identity sleep-time=100000 ! "
                      "appsink name=sink sync=false emit-signals=false max-buffers=10 drop=false");
        ASSERT_FALSE(HasFatalFailure());
        GstBuffer* buffer = gst_buffer_new_allocate(nullptr, 1, nullptr);
        ASSERT_NE(buffer, nullptr);
        GST_BUFFER_PTS(buffer) = 123;
        const auto submitted = Clock::now();
        ASSERT_EQ(gst_app_src_push_buffer(GST_APP_SRC(pipeline.source), buffer), GST_FLOW_OK);
        // PLAYING confirms preroll reached the sink, without pulling any sample.
        ASSERT_EQ(gst_element_get_state(pipeline.pipeline, nullptr, nullptr, 3 * GST_SECOND),
                  GST_STATE_CHANGE_SUCCESS);
        const auto ready = Clock::now();
        if (delay_consumption) {
            std::this_thread::sleep_for(std::chrono::milliseconds{150});
        }
        GstSample* sample = gst_app_sink_try_pull_sample(GST_APP_SINK(pipeline.sink), GST_SECOND);
        const auto pulled = Clock::now();
        ASSERT_NE(sample, nullptr);
        const auto pts = GST_BUFFER_PTS(gst_sample_get_buffer(sample));
        gst_sample_unref(sample);
        EXPECT_EQ(pts, 123U);
        const auto arrival = pipeline.observer.take(pts, submitted, pulled);
        ASSERT_TRUE(arrival);
        EXPECT_GE(*arrival - submitted, std::chrono::milliseconds{100});
        EXPECT_LE(*arrival, ready);
        if (delay_consumption) {
            EXPECT_GE(pulled - *arrival, std::chrono::milliseconds{150});
        }
    }
}

TEST(ConsumerDecodeTiming, RealSinkPadObservesBufferListPtsWithoutPulling) {
    using Clock = DecodeArrivalObserver::Clock;
    ArrivalPipeline pipeline;
    pipeline.open("appsrc name=src format=time ! appsink name=sink buffer-list=true "
                  "sync=false emit-signals=false max-buffers=10 drop=false");
    ASSERT_FALSE(HasFatalFailure());
    GstBufferList* list = gst_buffer_list_new();
    ASSERT_NE(list, nullptr);
    for (const auto pts : {123U, 456U}) {
        GstBuffer* buffer = gst_buffer_new_allocate(nullptr, 1, nullptr);
        ASSERT_NE(buffer, nullptr);
        GST_BUFFER_PTS(buffer) = pts;
        gst_buffer_list_add(list, buffer);
    }
    const auto submitted = Clock::now();
    ASSERT_EQ(gst_app_src_push_buffer_list(GST_APP_SRC(pipeline.source), list), GST_FLOW_OK);
    ASSERT_EQ(gst_element_get_state(pipeline.pipeline, nullptr, nullptr, 3 * GST_SECOND),
              GST_STATE_CHANGE_SUCCESS);
    const auto ready = Clock::now();
    for (const auto pts : {123U, 456U}) {
        const auto arrival = pipeline.observer.take(pts, submitted, ready);
        ASSERT_TRUE(arrival) << pts;
        EXPECT_GE(*arrival, submitted);
        EXPECT_LE(*arrival, ready);
    }
    GstSample* sample = gst_app_sink_try_pull_sample(GST_APP_SINK(pipeline.sink), GST_SECOND);
    ASSERT_NE(sample, nullptr);
    auto* received = gst_sample_get_buffer_list(sample);
    ASSERT_NE(received, nullptr);
    EXPECT_EQ(gst_buffer_list_length(received), 2U);
    gst_sample_unref(sample);
}

TEST(ConsumerDecodeCaps, ExplicitExtendedProfilesOpenSoftwareDecoder) {
    for (const auto caps : {VideoProfile{1920,1080,60},VideoProfile{2560,1440,30},VideoProfile{800,480,60}}) {
        DecodeConfig config;
        config.caps = caps;
        config.backend = aa::consumer::DecodeBackend::software;
        auto helper = DecodeHelper::open(config);
        ASSERT_TRUE(helper) << static_cast<int>(helper.error().code());
        EXPECT_FALSE(helper.value().report().selected_element.empty());
    }
    DecodeConfig hevc;
    hevc.caps = {1920,1080,60,aa::protocol::VideoCodec::h265};
    const auto report = DecodeHelper::probe_backends(hevc.caps.codec);
    auto opened = DecodeHelper::open(hevc);
    EXPECT_EQ(opened.has_value(),report.software_path_available && aa::consumer::select_backend(report,hevc.backend).usable);
    if (!opened) { EXPECT_EQ(opened.error().code(),ErrorCode::channel_decode_unavailable); }
}

TEST(ConsumerDecodeCaps, InstalledSoftwareCodecsDecodeSyntheticSingleFrame) {
    const std::pair<aa::protocol::VideoCodec,const char*> fixtures[] = {
        {aa::protocol::VideoCodec::h265,"h265_480p30_gray_1f.hevc"},
        {aa::protocol::VideoCodec::vp9,"vp9_480p30_gray_1f.ivf"},
        {aa::protocol::VideoCodec::av1,"av1_480p30_gray_1f.ivf"}};
    for (const auto& [codec,name] : fixtures) {
        SCOPED_TRACE(name);
        const auto report = DecodeHelper::probe_backends(codec);
        DecodeConfig config;
        config.caps = {800,480,30,codec};
        config.backend = aa::consumer::DecodeBackend::software;
        unsigned frames = 0;
        config.on_frame = [&](const aa::consumer::DecodedFrame& frame) {
            ++frames;
            EXPECT_EQ(frame.width,800);
            EXPECT_EQ(frame.height,480);
            EXPECT_EQ(frame.fps,30);
            EXPECT_EQ(frame.i420.size(),800u*480u*3u/2u);
        };
        auto helper = DecodeHelper::open(config);
        const bool available = report.software_path_available && aa::consumer::select_backend(report,config.backend).usable;
        ASSERT_EQ(helper.has_value(),available);
        if (!available) { EXPECT_EQ(helper.error().code(),ErrorCode::channel_decode_unavailable); continue; }
        const auto base = fixture_path();
        auto payload = read_file(base.substr(0,base.find_last_of('/')+1)+name);
        ASSERT_FALSE(payload.empty());
        if (codec != aa::protocol::VideoCodec::h265) {
            ASSERT_GT(payload.size(),44u); // one IVF file header and frame header
            payload.erase(payload.begin(),payload.begin()+44);
        }
        ASSERT_TRUE(helper.value().submit(VideoAccessUnit{1,1,1,true,std::move(payload)}));
        ASSERT_TRUE(helper.value().end_of_stream());
        const auto until = std::chrono::steady_clock::now()+std::chrono::seconds{3};
        while (frames == 0 && std::chrono::steady_clock::now() < until) {
            auto result = helper.value().pump(Milliseconds{20});
            ASSERT_TRUE(result) << aa::to_string(result.error().code());
        }
        EXPECT_EQ(frames,1u);
    }
}

#include "../video_socket/large_au_fixture.hpp"
TEST(ConsumerDecodeCaps, FillerPaddedLargeKeyframesDecodeAt1080pAnd1440p) {
    struct Case final {
        aa::protocol::VideoProfile profile;
        std::size_t target_bytes;
    };
    const Case cases[] = {
        {{1920, 1080, 60, aa::protocol::VideoCodec::h264}, aa::videotest::kLargeAu1080pMinBytes},
        {{2560, 1440, 60, aa::protocol::VideoCodec::h265}, aa::videotest::kLargeAu1440pMinBytes},
    };
    for (const auto& c : cases) {
        SCOPED_TRACE(std::to_string(c.profile.width) + "x" + std::to_string(c.profile.height) +
                     ":" + aa::protocol::codec_name(c.profile.codec));
        auto payload = aa::videotest::make_padded_keyframe(c.profile.codec, c.target_bytes);
        ASSERT_EQ(payload.size(), c.target_bytes);
        const auto parsed = aa::videotest::parse_and_verify_annex_b(payload, c.profile.codec);
        ASSERT_TRUE(parsed.ok);
        ASSERT_EQ(parsed.filler_nals, 1U);

        const auto report = DecodeHelper::probe_backends(c.profile.codec);
        DecodeConfig config;
        config.caps = c.profile;
        config.backend = aa::consumer::DecodeBackend::software;
        unsigned frames = 0;
        config.on_frame = [&](const aa::consumer::DecodedFrame& frame) {
            ++frames;
            EXPECT_EQ(frame.width, c.profile.width);
            EXPECT_EQ(frame.height, c.profile.height);
            EXPECT_EQ(frame.fps, c.profile.fps);
            EXPECT_EQ(frame.i420.size(),
                      static_cast<std::size_t>(c.profile.width) * c.profile.height * 3U / 2U);
        };
        auto helper = DecodeHelper::open(config);
        const bool available =
            report.software_path_available &&
            aa::consumer::select_backend(report, config.backend).usable;
        ASSERT_EQ(helper.has_value(), available);
        if (!available) {
            EXPECT_EQ(helper.error().code(), ErrorCode::channel_decode_unavailable);
            continue;
        }
        ASSERT_TRUE(helper.value().submit(VideoAccessUnit{1, 1, 1, true, std::move(payload), c.profile}));
        ASSERT_TRUE(helper.value().end_of_stream());
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds{5};
        while (frames == 0 && std::chrono::steady_clock::now() < until) {
            auto result = helper.value().pump(Milliseconds{20});
            ASSERT_TRUE(result) << aa::to_string(result.error().code());
        }
        EXPECT_EQ(frames, 1U);
    }
}

#include "../../tools/video_capabilities.hpp"
TEST(ConsumerDecodeCaps, RuntimeCodecAdmissionNamesMissingElementsAndHonorsSelection) {
    const std::pair<aa::protocol::VideoCodec,const char*> codecs[] = {
        {aa::protocol::VideoCodec::h264,"avdec_h264"}, {aa::protocol::VideoCodec::h265,"avdec_h265"},
        {aa::protocol::VideoCodec::vp9,"vp9dec"}, {aa::protocol::VideoCodec::av1,"dav1ddec"}};
    for (const auto& [codec,element] : codecs) {
        DecodeReport report;
        report.backends = {{"nvv4l2decoder",true,true,false,false,"factory absent"},
                           {element,false,false,false,false,"factory absent"}};
        auto error = aa::tools::unavailable_codec(codec,aa::consumer::DecodeBackend::software,report);
        EXPECT_NE(error.find(aa::protocol::codec_name(codec)),std::string::npos);
        EXPECT_NE(error.find(element),std::string::npos);
        report.backends[1].available = report.backends[1].viable = true;
        EXPECT_TRUE(aa::tools::unavailable_codec(codec,aa::consumer::DecodeBackend::software,report).empty());
        EXPECT_TRUE(aa::tools::unavailable_codec(codec,aa::consumer::DecodeBackend::automatic,report).empty());
        EXPECT_NE(aa::tools::unavailable_codec(codec,aa::consumer::DecodeBackend::nvidia,report).find("nvv4l2decoder"),std::string::npos);
        report.backends[0].available = report.backends[0].viable = true;
        EXPECT_TRUE(aa::tools::unavailable_codec(codec,aa::consumer::DecodeBackend::nvidia,report).empty());
        report.backends[0].viable = false;
        report.backends[0].cause = "sink caps reject codec";
        EXPECT_NE(aa::tools::unavailable_codec(codec,aa::consumer::DecodeBackend::nvidia,report).find("sink caps reject codec"),std::string::npos);
        report.software_path_available = false;
        report.software_path_cause = "codec parser absent";
        EXPECT_NE(aa::tools::unavailable_codec(codec,aa::consumer::DecodeBackend::software,report).find("parser absent"),std::string::npos);
    }
}

// ---------------------------------------------------------------------------
// #493: `disable-dpb` on nvv4l2decoder. Hosts have no NVIDIA elements, so these
// stand in for them: a decoder with the same names, caps and property around a
// software decoder, which notes the property when its caps arrive (when the
// real element applies it), and a pass-through nvvidconv.
// ---------------------------------------------------------------------------
namespace {

struct FakeNvidia final {
    static inline std::mutex mutex;
    static inline std::vector<bool> applied; // one entry per caps event
    static inline std::string alignment;
    static inline bool has_property{};
};

struct FakeDecoder final {
    GstBin parent;
    gboolean disable_dpb;
};
struct FakeDecoderClass final {
    GstBinClass parent;
};

GstStaticPadTemplate fake_sink = GST_STATIC_PAD_TEMPLATE("sink", GST_PAD_SINK, GST_PAD_ALWAYS,
    GST_STATIC_CAPS("video/x-h264,stream-format=byte-stream,alignment=au"));
GstStaticPadTemplate fake_src = GST_STATIC_PAD_TEMPLATE("src", GST_PAD_SRC, GST_PAD_ALWAYS,
    GST_STATIC_CAPS("video/x-raw"));
GstStaticPadTemplate raw_sink = GST_STATIC_PAD_TEMPLATE("sink", GST_PAD_SINK, GST_PAD_ALWAYS,
    GST_STATIC_CAPS("video/x-raw"));

void fake_class(gpointer klass, gpointer data) {
    auto* element = GST_ELEMENT_CLASS(klass);
    const bool decoder = GPOINTER_TO_INT(data) != 0;
    gst_element_class_add_static_pad_template(element, decoder ? &fake_sink : &raw_sink);
    gst_element_class_add_static_pad_template(element, &fake_src);
    gst_element_class_set_static_metadata(element, "fake", "Codec/Decoder/Video", "test stand-in", "test");
    if (GPOINTER_TO_INT(data) != 2) { return; }
    auto* object = G_OBJECT_CLASS(klass);
    object->set_property = [](GObject* self, guint, const GValue* value, GParamSpec*) {
        reinterpret_cast<FakeDecoder*>(self)->disable_dpb = g_value_get_boolean(value);
    };
    object->get_property = [](GObject* self, guint, GValue* value, GParamSpec*) {
        g_value_set_boolean(value, reinterpret_cast<FakeDecoder*>(self)->disable_dpb);
    };
    g_object_class_install_property(object, 1, g_param_spec_boolean("disable-dpb", "", "", FALSE,
        static_cast<GParamFlags>(G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS)));
}

void wrap(GstElement* self, GstElement* inner) {
    gst_bin_add(GST_BIN(self), inner);
    for (const char* name : {"sink", "src"}) {
        auto* target = gst_element_get_static_pad(inner, name);
        gst_element_add_pad(self, gst_ghost_pad_new(name, target));
        gst_object_unref(target);
    }
}

void fake_decoder_init(GTypeInstance* instance, gpointer) {
    auto* inner = gst_element_factory_make("avdec_h264", nullptr);
    if (inner == nullptr) { inner = gst_element_factory_make("openh264dec", nullptr); }
    wrap(GST_ELEMENT(instance), inner);
    auto* sink = gst_element_get_static_pad(GST_ELEMENT(instance), "sink");
    gst_pad_add_probe(sink, GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM,
        [](GstPad*, GstPadProbeInfo* info, gpointer data) {
            auto* event = GST_PAD_PROBE_INFO_EVENT(info);
            if (GST_EVENT_TYPE(event) == GST_EVENT_CAPS) {
                GstCaps* caps = nullptr;
                gst_event_parse_caps(event, &caps);
                const char* alignment = gst_structure_get_string(gst_caps_get_structure(caps, 0), "alignment");
                const std::lock_guard lock(FakeNvidia::mutex);
                FakeNvidia::alignment = alignment != nullptr ? alignment : "";
                FakeNvidia::applied.push_back(FakeNvidia::has_property &&
                                              static_cast<FakeDecoder*>(data)->disable_dpb != FALSE);
            }
            return GST_PAD_PROBE_OK;
        }, instance, nullptr);
    gst_object_unref(sink);
}

GType fake_type(const char* name, int kind, GInstanceInitFunc init) {
    if (const GType known = g_type_from_name(name); known != 0) { return known; }
    GTypeInfo info{};
    info.class_size = sizeof(FakeDecoderClass);
    info.class_init = fake_class;
    info.class_data = GINT_TO_POINTER(kind);
    info.instance_size = sizeof(FakeDecoder);
    info.instance_init = init;
    return g_type_register_static(GST_TYPE_BIN, name, &info, static_cast<GTypeFlags>(0));
}

class ConsumerDecodeDpb : public testing::Test {
protected:
    void SetUp() override {
        gst_init(nullptr, nullptr);
        for (const char* name : {"nvv4l2decoder", "nvvidconv"}) {
            if (auto* real = gst_element_factory_find(name)) {
                gst_object_unref(real);
                GTEST_SKIP() << "the real " << name << " is installed";
            }
        }
        if (!DecodeHelper::probe_backends().software_path_available ||
            !select_backend(DecodeHelper::probe_backends(), DecodeBackend::software).usable) {
            GTEST_SKIP() << "no software H.264 decoder to stand behind the fake";
        }
        units = parse_annexb_units(read_file(fixture_path()));
        ASSERT_EQ(units.size(), 90U);
    }
    void TearDown() override {
        for (const char* name : {"nvv4l2decoder", "nvvidconv"}) {
            if (auto* fake = registered ? gst_element_factory_find(name) : nullptr) {
                gst_registry_remove_feature(gst_registry_get(), GST_PLUGIN_FEATURE(fake));
                gst_object_unref(fake);
            }
        }
    }

    void install(bool with_property) {
        registered = true;
        FakeNvidia::applied.clear();
        FakeNvidia::alignment.clear();
        FakeNvidia::has_property = with_property;
        ASSERT_TRUE(gst_element_register(nullptr, "nvv4l2decoder", GST_RANK_NONE, with_property
            ? fake_type("AaFakeNvDecoder", 2, fake_decoder_init)
            : fake_type("AaFakeOldNvDecoder", 1, fake_decoder_init)));
        ASSERT_TRUE(gst_element_register(nullptr, "nvvidconv", GST_RANK_NONE,
            fake_type("AaFakeNvvidconv", 0, [](GTypeInstance* self, gpointer) {
                wrap(GST_ELEMENT(self), gst_element_factory_make("identity", nullptr));
            })));
    }

    // The fixture's SPS stating two reference frames instead of one: the same
    // pictures decode, but the buffer may no longer go.
    [[nodiscard]] static std::vector<std::uint8_t> several_references(const std::vector<std::uint8_t>& unit) {
        using namespace aa::consumer::gpu;
        const auto codec = aa::protocol::VideoCodec::h264;
        const auto before = inspect_access_unit(codec, unit);
        for (std::size_t bit = 0; bit < 64 * 8; ++bit) {
            auto changed = unit;
            changed[bit / 8] = static_cast<std::uint8_t>(changed[bit / 8] ^ (0x80U >> (bit % 8)));
            const auto info = inspect_access_unit(codec, changed);
            if (info.dpb != DpbVerdict::skippable && !info.error && info.sequence == before.sequence &&
                info.order.poc_type == before.order.poc_type && info.order.max_references == 2U) {
                return changed;
            }
        }
        return {};
    }

    void open(DecodeExecution execution, bool upload) {
        DecodeConfig config;
        config.caps = kPrimaryCaps;
        config.backend = DecodeBackend::nvidia;
        config.execution = execution;
        config.gpu_upload = upload;
        config.on_frame = [this](const DecodedFrame& frame) { delivered.push_back(frame.timestamp_ns); };
        auto opened = DecodeHelper::open(std::move(config));
        ASSERT_TRUE(opened) << static_cast<int>(opened.error().code());
        helper.emplace(std::move(opened.value()));
    }

    // Submits as a display does: a refused unit is kept and pump() runs first.
    void feed(const std::vector<std::uint8_t>& data, bool idr) {
        const VideoAccessUnit unit{next, next, kTimestampBaseNs + next * kFramePeriodNs, idr, data};
        ++next;
        for (int attempt = 0; attempt < 200; ++attempt) {
            const auto submitted = helper->submit(unit);
            if (submitted) { return; }
            ASSERT_EQ(submitted.error().code(), ErrorCode::ipc_queue_full);
            ++refused;
            ASSERT_TRUE(helper->pump(Milliseconds{20}));
        }
        FAIL() << "still refused";
    }

    void finish() {
        ASSERT_TRUE(helper->end_of_stream());
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{10};
        while (delivered.size() < next && std::chrono::steady_clock::now() < deadline) {
            ASSERT_TRUE(helper->pump(Milliseconds{50}));
        }
        ASSERT_EQ(delivered.size(), next);
        for (std::size_t i = 0; i < delivered.size(); ++i) {
            EXPECT_EQ(delivered[i], kTimestampBaseNs + i * kFramePeriodNs);
        }
        EXPECT_EQ(helper->report().frames_unmatched, 0U);
    }

    // What the decoder was configured with, repeats left out: the parser may
    // send its caps again once it has read the SPS.
    [[nodiscard]] static std::vector<bool> applied() {
        const std::lock_guard lock(FakeNvidia::mutex);
        auto values = FakeNvidia::applied;
        values.erase(std::unique(values.begin(), values.end()), values.end());
        return values;
    }

    bool registered{};
    std::vector<AnnexBUnit> units;
    std::vector<std::uint64_t> delivered;
    std::optional<DecodeHelper> helper;
    std::uint64_t next{};
    int refused{};
};

} // namespace

TEST_F(ConsumerDecodeDpb, GoesOffBeforeTheDecoderIsConfiguredWhenTheSpsProvesItUnneeded) {
    for (const bool upload : {false, true}) {
        SCOPED_TRACE(upload ? "gpu_upload, worker" : "nvdec_cpu");
        install(true);
        delivered.clear();
        next = 0;
        open(upload ? DecodeExecution::worker : DecodeExecution::synchronous, upload);
        // Nothing is known yet, so the decoder must not have been configured.
        std::this_thread::sleep_for(std::chrono::milliseconds{100});
        EXPECT_TRUE(applied().empty());
        EXPECT_EQ(helper->report().decoder_dpb, DecoderDpb::not_applicable);
        for (std::size_t i = 0; i < 10; ++i) { feed(units[i].data, units[i].idr); }
        finish();
        EXPECT_EQ(applied(), std::vector<bool>{true});
        EXPECT_EQ(FakeNvidia::alignment, "au");
        EXPECT_EQ(helper->report().decoder_dpb, DecoderDpb::disabled);
        helper.reset();
        TearDown();
    }
}

TEST_F(ConsumerDecodeDpb, IsKeptWithoutProof) {
    install(true);
    const auto weaker = several_references(units[0].data);
    ASSERT_FALSE(weaker.empty());
    open(DecodeExecution::synchronous, false);
    feed(weaker, true);
    // A later proof does not switch a running decoder.
    for (std::size_t i = 1; i < 10; ++i) { feed(units[i].data, units[i].idr); }
    finish();
    EXPECT_EQ(applied(), std::vector<bool>{false});
    EXPECT_EQ(helper->report().decoder_dpb, DecoderDpb::kept);
}

TEST_F(ConsumerDecodeDpb, ComesBackAtAnIdrWhoseSpsNeedsItAndLosesNoPicture) {
    for (const bool upload : {false, true}) {
        SCOPED_TRACE(upload ? "gpu_upload, worker" : "nvdec_cpu");
        install(true);
        delivered.clear();
        next = 0;
        refused = 0;
        const auto weaker = several_references(units[0].data);
        ASSERT_FALSE(weaker.empty());
        open(upload ? DecodeExecution::worker : DecodeExecution::synchronous, upload);
        for (std::size_t i = 0; i < 5; ++i) { feed(units[i].data, units[i].idr); }
        feed(weaker, true);
        for (std::size_t i = 1; i < 5; ++i) { feed(units[i].data, units[i].idr); }
        finish();
        EXPECT_GT(refused, 0); // the pictures before it came out first
        EXPECT_EQ(applied(), (std::vector<bool>{true, false}));
        EXPECT_EQ(helper->report().decoder_dpb, DecoderDpb::kept);
        helper.reset();
        TearDown();
    }
}

TEST_F(ConsumerDecodeDpb, ACallerThatDropsTheRefusedIdrRecoversAtTheNextOne) {
    install(true);
    const auto weaker = several_references(units[0].data);
    ASSERT_FALSE(weaker.empty());
    open(DecodeExecution::synchronous, false);
    for (std::size_t i = 0; i < 5; ++i) { feed(units[i].data, units[i].idr); }
    const auto submit = [&](std::uint64_t id, const std::vector<std::uint8_t>& data, bool idr) {
        return helper->submit(VideoAccessUnit{id, id, kTimestampBaseNs + id * kFramePeriodNs, idr, data});
    };
    const auto refusal = submit(next, weaker, true);
    ASSERT_FALSE(refusal);
    EXPECT_EQ(refusal.error().code(), ErrorCode::ipc_queue_full);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
    while (delivered.size() < next && std::chrono::steady_clock::now() < deadline) {
        ASSERT_TRUE(helper->pump(Milliseconds{20}));
    }
    ASSERT_EQ(delivered.size(), next);
    // The picture after the dropped IDR is refused, not pushed into the ended stream.
    const auto orphan = submit(next + 1, units[1].data, false);
    ASSERT_FALSE(orphan);
    EXPECT_EQ(orphan.error().code(), ErrorCode::ipc_consumer_rejected);
    feed(units[0].data, true);
    for (std::size_t i = 1; i < 5; ++i) { feed(units[i].data, units[i].idr); }
    finish();
    EXPECT_EQ(helper->report().decoder_dpb, DecoderDpb::disabled); // the new IDR has the proof again
}

TEST_F(ConsumerDecodeDpb, ADecoderWithoutThePropertyStillDecodes) {
    install(false);
    open(DecodeExecution::synchronous, false);
    EXPECT_EQ(helper->report().decoder_dpb, DecoderDpb::no_control);
    for (std::size_t i = 0; i < 10; ++i) { feed(units[i].data, units[i].idr); }
    finish();
    EXPECT_EQ(applied(), std::vector<bool>{false});
}

TEST_F(ConsumerDecodeDpb, SoftwareDecodersAreLeftAlone) {
    DecodeConfig config;
    config.caps = kPrimaryCaps;
    config.backend = DecodeBackend::software;
    config.on_frame = [this](const DecodedFrame& frame) { delivered.push_back(frame.timestamp_ns); };
    auto opened = DecodeHelper::open(std::move(config));
    ASSERT_TRUE(opened);
    helper.emplace(std::move(opened.value()));
    for (std::size_t i = 0; i < 10; ++i) { feed(units[i].data, units[i].idr); }
    finish();
    EXPECT_EQ(helper->report().decoder_dpb, DecoderDpb::not_applicable);
}
