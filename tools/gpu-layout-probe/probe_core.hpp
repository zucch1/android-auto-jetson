// SPDX-License-Identifier: GPL-3.0-or-later
// Pure helpers of the #85 layout probe: Annex-B access-unit splitting, the
// I420 -> RGB reference conversion, PSNR and JSON text. No V4L2, EGL or
// vendor header, so tools/gpu-layout-probe/selftest.cpp checks them on any host.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace aa::gpu_probe {

enum class Codec { h264, h265 };

struct NalUnit {
    std::size_t start{};  // first header byte
    std::size_t end{};    // one past the last payload byte
    unsigned type{};
    bool vcl{};
    bool first_slice{};   // first slice/segment of a picture
};

// Byte ranges of NAL units in an Annex-B stream (3- or 4-byte start codes).
inline std::vector<NalUnit> split_nals(const std::vector<std::uint8_t>& data, Codec codec) {
    std::vector<std::size_t> starts;
    for (std::size_t i = 0; i + 3 <= data.size(); ++i) {
        if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) {
            starts.push_back(i + 3);
            i += 2;
        }
    }
    std::vector<NalUnit> nals;
    for (std::size_t n = 0; n < starts.size(); ++n) {
        NalUnit nal;
        nal.start = starts[n];
        std::size_t end = n + 1 < starts.size() ? starts[n + 1] - 3 : data.size();
        while (end > nal.start && data[end - 1] == 0) {
            --end; // trailing zero bytes belong to the next start code
        }
        nal.end = end;
        const std::size_t header = codec == Codec::h264 ? 1 : 2;
        if (nal.end < nal.start + header + 1) {
            if (nal.end > nal.start) {
                nal.type = codec == Codec::h264 ? (data[nal.start] & 0x1fU) : ((data[nal.start] >> 1U) & 0x3fU);
                nals.push_back(nal);
            }
            continue;
        }
        if (codec == Codec::h264) {
            nal.type = data[nal.start] & 0x1fU;
            nal.vcl = nal.type >= 1 && nal.type <= 5;
            // first_mb_in_slice is ue(v); value 0 is the single bit "1".
            nal.first_slice = nal.vcl && (data[nal.start + 1] & 0x80U) != 0;
        } else {
            nal.type = (data[nal.start] >> 1U) & 0x3fU;
            nal.vcl = nal.type <= 31;
            nal.first_slice = nal.vcl && (data[nal.start + 2] & 0x80U) != 0;
        }
        nals.push_back(nal);
    }
    return nals;
}

inline bool starts_access_unit(const NalUnit& nal, Codec codec) {
    if (nal.vcl) {
        return nal.first_slice;
    }
    if (codec == Codec::h264) {
        // AUD, SPS, PPS, SEI and 14-18 precede the first VCL NAL of an AU.
        return nal.type == 9 || nal.type == 7 || nal.type == 8 || nal.type == 6
            || (nal.type >= 14 && nal.type <= 18);
    }
    // AUD, VPS, SPS, PPS, prefix SEI, 41-44, 48-55.
    return nal.type == 35 || nal.type == 32 || nal.type == 33 || nal.type == 34 || nal.type == 39
        || (nal.type >= 41 && nal.type <= 44) || (nal.type >= 48 && nal.type <= 55);
}

struct AccessUnit {
    std::size_t begin{}; // includes the leading start code
    std::size_t end{};
    bool random_access{};
    bool has_picture{}; // carries a VCL NAL, so one output picture is expected
};

// Access units in decode order. An AU begins at an AU-starting non-VCL NAL or
// a first slice that follows a VCL NAL of the current AU.
inline std::vector<AccessUnit> split_access_units(const std::vector<std::uint8_t>& data, Codec codec) {
    const auto nals = split_nals(data, codec);
    std::vector<AccessUnit> units;
    bool have_vcl = false;
    for (const NalUnit& nal : nals) {
        const std::size_t with_start_code = nal.start >= 4 && data[nal.start - 4] == 0 ? nal.start - 4 : nal.start - 3;
        if (units.empty() || (have_vcl && starts_access_unit(nal, codec))) {
            units.push_back(AccessUnit{with_start_code, nal.end, false, false});
            have_vcl = false;
        }
        units.back().end = nal.end;
        if (nal.vcl) {
            have_vcl = true;
            units.back().has_picture = true;
            const bool irap = codec == Codec::h264 ? nal.type == 5 : (nal.type >= 16 && nal.type <= 23);
            units.back().random_access = units.back().random_access || irap;
        }
    }
    return units;
}

struct Rgb {
    std::uint8_t r, g, b;
};

enum class Matrix { bt601, bt709 };

// Limited-range Y'CbCr to RGB8, the reference the sampler is compared with.
inline Rgb ycbcr_to_rgb(int y, int cb, int cr, Matrix matrix) {
    const double kr = matrix == Matrix::bt709 ? 0.2126 : 0.299;
    const double kb = matrix == Matrix::bt709 ? 0.0722 : 0.114;
    const double kg = 1.0 - kr - kb;
    const double yn = (y - 16) / 219.0;
    const double pb = (cb - 128) / 224.0;
    const double pr = (cr - 128) / 224.0;
    const double r = yn + 2.0 * (1.0 - kr) * pr;
    const double b = yn + 2.0 * (1.0 - kb) * pb;
    const double g = (yn - kr * r - kb * b) / kg;
    const auto clamp8 = [](double value) {
        return static_cast<std::uint8_t>(std::lround(std::clamp(value, 0.0, 1.0) * 255.0));
    };
    return Rgb{clamp8(r), clamp8(g), clamp8(b)};
}

// Tightly packed I420 of width x height -> RGBA8 rows top to bottom, chroma
// nearest (each chroma sample covers a 2x2 block).
inline std::vector<std::uint8_t> i420_to_rgba(const std::uint8_t* i420, unsigned width, unsigned height,
                                              Matrix matrix) {
    std::vector<std::uint8_t> rgba(static_cast<std::size_t>(width) * height * 4);
    const std::uint8_t* y_plane = i420;
    const std::uint8_t* u_plane = y_plane + static_cast<std::size_t>(width) * height;
    const unsigned chroma_width = (width + 1) / 2;
    const std::uint8_t* v_plane = u_plane + static_cast<std::size_t>(chroma_width) * ((height + 1) / 2);
    for (unsigned row = 0; row < height; ++row) {
        for (unsigned column = 0; column < width; ++column) {
            const std::size_t chroma = static_cast<std::size_t>(row / 2) * chroma_width + column / 2;
            const Rgb rgb = ycbcr_to_rgb(y_plane[static_cast<std::size_t>(row) * width + column], u_plane[chroma],
                                         v_plane[chroma], matrix);
            std::uint8_t* out = &rgba[(static_cast<std::size_t>(row) * width + column) * 4];
            out[0] = rgb.r;
            out[1] = rgb.g;
            out[2] = rgb.b;
            out[3] = 255;
        }
    }
    return rgba;
}

// PSNR over RGB (alpha ignored) of the rectangle [x0, x1) x [y0, y1).
// `flip_b` compares against b mirrored vertically (an orientation control).
inline double psnr_rgba(const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b, unsigned width,
                        unsigned height, unsigned x0, unsigned y0, unsigned x1, unsigned y1, bool flip_b = false) {
    double squared = 0.0;
    std::size_t samples = 0;
    for (unsigned row = y0; row < y1 && row < height; ++row) {
        const unsigned row_b = flip_b ? height - 1 - row : row;
        for (unsigned column = x0; column < x1 && column < width; ++column) {
            for (unsigned channel = 0; channel < 3; ++channel) {
                const double difference = static_cast<double>(a[(static_cast<std::size_t>(row) * width + column) * 4 + channel])
                    - static_cast<double>(b[(static_cast<std::size_t>(row_b) * width + column) * 4 + channel]);
                squared += difference * difference;
                ++samples;
            }
        }
    }
    if (samples == 0) {
        return 0.0;
    }
    const double mse = squared / static_cast<double>(samples);
    if (mse == 0.0) {
        return std::numeric_limits<double>::infinity();
    }
    return 10.0 * std::log10(255.0 * 255.0 / mse);
}

inline std::uint64_t align_up(std::uint64_t value, std::uint64_t alignment) {
    return alignment == 0 ? value : (value + alignment - 1) / alignment * alignment;
}

// Row alignments (powers of two, 2..1024) for which pitch * align(coded_height)
// equals the reported plane-1 offset: candidate plane1_row_alignment values.
inline std::vector<unsigned> plane1_row_alignments(std::uint64_t reported_offset, std::uint64_t pitch,
                                                   unsigned coded_height) {
    std::vector<unsigned> matches;
    for (unsigned alignment = 2; alignment <= 1024; alignment *= 2) {
        if (pitch * align_up(coded_height, alignment) == reported_offset) {
            matches.push_back(alignment);
        }
    }
    return matches;
}

constexpr std::uint32_t fourcc_of(char a, char b, char c, char d) {
    return static_cast<std::uint32_t>(static_cast<unsigned char>(a))
        | (static_cast<std::uint32_t>(static_cast<unsigned char>(b)) << 8U)
        | (static_cast<std::uint32_t>(static_cast<unsigned char>(c)) << 16U)
        | (static_cast<std::uint32_t>(static_cast<unsigned char>(d)) << 24U);
}

// The coded OUTPUT format to request, chosen from what VIDIOC_ENUM_FMT
// offered. H.265 is 'HEVC' in the V4L2 UAPI; E3 recorded the decoder
// offering 'H265', so either is taken, preferring the UAPI code. Nothing is
// assumed: a code the decoder did not offer is never requested.
inline std::optional<std::uint32_t> choose_coded_format(Codec codec, const std::vector<std::uint32_t>& offered) {
    const auto has = [&offered](std::uint32_t code) {
        return std::find(offered.begin(), offered.end(), code) != offered.end();
    };
    const std::vector<std::uint32_t> preferred = codec == Codec::h264
        ? std::vector<std::uint32_t>{fourcc_of('H', '2', '6', '4')}
        : std::vector<std::uint32_t>{fourcc_of('H', 'E', 'V', 'C'), fourcc_of('H', '2', '6', '5')};
    for (const std::uint32_t code : preferred) {
        if (has(code)) {
            return code;
        }
    }
    return std::nullopt;
}

// Per-candidate pixel evidence. A pass needs every attempted frame imported
// AND compared against its reference, at least `required` of them, and both
// the whole-frame and edge PSNR at the threshold. Imports alone prove nothing.
struct PixelEvidence {
    unsigned attempts{};
    unsigned imported{};
    unsigned compared{};
    double psnr_min{1e9};
    double edge_min{1e9};
};

inline bool pixel_pass(const PixelEvidence& evidence, unsigned required, double threshold) {
    return required > 0 && evidence.attempts >= required && evidence.imported == evidence.attempts
        && evidence.compared == evidence.attempts && evidence.psnr_min >= threshold && evidence.edge_min >= threshold;
}

// `requested` is the count asked for (--sweep-frames / --check-frames). It
// is never shrunk to what a short decode produced: missing frames make the
// evidence incomplete, and incomplete evidence is never a pass.
struct CandidateVerdict {
    bool evidence_complete{};
    bool pixel_pass{};
};

inline CandidateVerdict judge(const PixelEvidence& evidence, unsigned requested, double threshold) {
    return CandidateVerdict{requested > 0 && evidence.attempts >= requested,
                            pixel_pass(evidence, requested, threshold)};
}

// (buffer index, plane) -> (inode, allocation size), observed by a fresh
// EXPBUF + fstat.
using IdentityMap = std::map<std::pair<std::uint32_t, std::uint32_t>, std::pair<std::uint64_t, std::uint64_t>>;

inline bool same_identities(const IdentityMap& before, const IdentityMap& after) {
    return !before.empty() && before == after;
}

// ---- drain and completeness --------------------------------------------------

// How a drain was asked for. Both are public V4L2: the decoder command of the
// stateful decoder interface, and the older convention of an OUTPUT buffer
// queued with bytesused 0 as end of stream.
enum class DrainMethod { decoder_cmd_stop, empty_output_buffer };

inline const char* drain_method_name(DrainMethod method) {
    return method == DrainMethod::decoder_cmd_stop ? "decoder_cmd_stop" : "empty_output_buffer";
}

// --drain: "auto" (the decoder command, then the empty buffer) or a comma
// separated order of "cmd-stop" and "empty-output".
inline std::optional<std::vector<DrainMethod>> parse_drains(std::string_view text) {
    if (text == "auto") {
        return std::vector<DrainMethod>{DrainMethod::decoder_cmd_stop, DrainMethod::empty_output_buffer};
    }
    std::vector<DrainMethod> methods;
    for (;;) {
        const auto comma = text.find(',');
        const auto name = text.substr(0, comma);
        if (name == "cmd-stop") {
            methods.push_back(DrainMethod::decoder_cmd_stop);
        } else if (name == "empty-output") {
            methods.push_back(DrainMethod::empty_output_buffer);
        } else {
            return std::nullopt;
        }
        if (comma == std::string_view::npos) {
            return methods;
        }
        text.remove_prefix(comma + 1);
    }
}

inline unsigned expected_pictures(const std::vector<AccessUnit>& units) {
    return static_cast<unsigned>(
        std::count_if(units.begin(), units.end(), [](const AccessUnit& unit) { return unit.has_picture; }));
}

// Bytes of one tightly packed I420 frame.
inline std::uint64_t i420_bytes(unsigned width, unsigned height) {
    return std::uint64_t{width} * height + 2 * std::uint64_t{(width + 1) / 2} * ((height + 1) / 2);
}

// Which pictures came back, by the timestamp each OUTPUT buffer was queued
// with (CAPTURE copies it). Totals alone cannot show a repeat hiding a loss.
struct IdentityCheck {
    std::vector<std::uint64_t> missing;  // queued, never returned
    std::vector<std::uint64_t> repeated; // returned more than once
    std::vector<std::uint64_t> unknown;  // returned, never queued with a picture
    [[nodiscard]] bool exact() const { return missing.empty() && repeated.empty() && unknown.empty(); }
};

inline IdentityCheck check_identities(const std::vector<std::uint64_t>& queued,
                                      const std::vector<std::uint64_t>& returned) {
    std::map<std::uint64_t, unsigned> counts;
    for (const std::uint64_t id : queued) {
        counts.emplace(id, 0U);
    }
    IdentityCheck check;
    for (const std::uint64_t id : returned) {
        const auto found = counts.find(id);
        if (found == counts.end()) {
            check.unknown.push_back(id);
        } else if (++found->second == 2) {
            check.repeated.push_back(id);
        }
    }
    for (const auto& [id, count] : counts) {
        if (count == 0) {
            check.missing.push_back(id);
        }
    }
    return check;
}

// What one decode (one clip fed and drained with one method) was observed to do.
struct DecodeEvidence {
    unsigned aus_total{};
    unsigned aus_queued{};
    unsigned splitter_pictures{}; // access units with a picture, per the probe's own splitter
    // Counts that do not come from that splitter.
    std::optional<unsigned> generated_pictures; // clip generation
    std::optional<unsigned> reference_pictures; // frames of the software decode
    unsigned requested{};                       // --check-frames
    unsigned pictures{};
    unsigned error_buffers{};        // CAPTURE buffers flagged V4L2_BUF_FLAG_ERROR
    unsigned output_error_buffers{}; // OUTPUT buffers returned with that flag
    std::vector<std::uint64_t> queued_ids, returned_ids; // timestamps
    std::vector<std::string> io_failures;                // unexpected dequeue errors, failed requeues
    bool capture_streamed{};
    bool drain_issued{};
    bool drain_accepted{};
    bool last_seen{};    // CAPTURE returned V4L2_BUF_FLAG_LAST
    // That LAST did not follow an accepted drain request, or came in a decode
    // with a SOURCE_CHANGE while CAPTURE was streaming (a boundary LAST).
    bool unsolicited_last{};
    // The CAPTURE format or pool may no longer describe the output, and the
    // probe does not renegotiate: no completion basis holds.
    bool source_change_while_streaming{};
    bool outputs_back{}; // every queued OUTPUT buffer came back
    bool timed_out{};    // the overall time limit ended the decode
    bool idle_ended{};   // the idle bound ended the wait
    bool eos_event{};    // V4L2_EVENT_EOS arrived after the drain request
    unsigned quiet_ms{}; // measured time without progress when the wait ended
    unsigned idle_ms{3000};
    unsigned qualifying_idle_ms{3000};

    [[nodiscard]] std::optional<unsigned> independent_pictures() const {
        return generated_pictures ? generated_pictures : reference_pictures;
    }
    [[nodiscard]] const char* independent_source() const {
        return generated_pictures ? "clip_generation" : (reference_pictures ? "software_decode" : "none");
    }
    [[nodiscard]] unsigned expected() const { return independent_pictures().value_or(splitter_pictures); }
};

// On what grounds a decode counts as finished.
enum class Completion {
    none,
    last_flag, // CAPTURE returned the drain's LAST and every OUTPUT buffer came back
    // No LAST at all, but exactly the independently expected pictures (each
    // timestamp once) and every OUTPUT buffer came back after an accepted drain
    // request, with no I/O error, and then nothing happened for the qualifying
    // idle bound. Weaker than LAST and always labelled as such: first measured
    // on the L4T R39.2.2 decoder, which never set LAST.
    all_pictures_then_idle,
    // The same with a shorter quiet period: diagnosis only, never evidence.
    short_idle,
};

inline const char* completion_name(Completion completion) {
    switch (completion) {
    case Completion::last_flag: return "v4l2_buf_flag_last";
    case Completion::all_pictures_then_idle: return "all_expected_pictures_then_idle_without_last";
    case Completion::short_idle: return "diagnostic_short_idle_without_last";
    case Completion::none: break;
    }
    return "none";
}

inline bool exact_pictures(const DecodeEvidence& evidence) {
    const auto independent = evidence.independent_pictures();
    return independent && *independent > 0 && evidence.pictures == *independent
        && evidence.splitter_pictures == *independent
        && check_identities(evidence.queued_ids, evidence.returned_ids).exact();
}

inline Completion completion_of(const DecodeEvidence& evidence) {
    if (evidence.timed_out || !evidence.outputs_back || !evidence.io_failures.empty()
        || evidence.source_change_while_streaming) {
        return Completion::none;
    }
    if (evidence.last_seen) {
        // Any other LAST ended the CAPTURE queue without draining anything.
        return evidence.drain_accepted && !evidence.unsolicited_last ? Completion::last_flag : Completion::none;
    }
    if (!evidence.drain_accepted || !evidence.idle_ended || evidence.error_buffers != 0
        || evidence.output_error_buffers != 0 || !exact_pictures(evidence)) {
        return Completion::none;
    }
    return evidence.idle_ms >= evidence.qualifying_idle_ms && evidence.quiet_ms >= evidence.qualifying_idle_ms
        ? Completion::all_pictures_then_idle
        : Completion::short_idle;
}

// "Incomplete" means the run proves less than asked; "failed" means the
// decoder did something wrong. Each reason names one cause.
struct DecodeVerdict {
    // The drain request was accepted, the drain finished, and there was no
    // ERROR buffer on either queue (an errored LAST included), I/O failure or
    // time limit.
    bool clean_drain{};
    bool enough_pictures{};       // >= requested
    bool all_expected_pictures{}; // exactly the independently expected ones, each once
    bool diagnostic{};            // run with an idle bound below the qualifying one
    Completion completion{Completion::none};
    std::vector<std::string> notes;     // how it completed, when not by LAST
    std::vector<std::string> failures;  // all of them
    std::vector<std::string> integrity; // those that are wrong whatever the drain method
    std::vector<std::string> incomplete;
    [[nodiscard]] bool complete() const { return failures.empty() && incomplete.empty(); }
};

inline DecodeVerdict assess_decode(const DecodeEvidence& evidence) {
    DecodeVerdict verdict;
    verdict.enough_pictures = evidence.requested > 0 && evidence.pictures >= evidence.requested;
    verdict.all_expected_pictures = exact_pictures(evidence);
    verdict.completion = completion_of(evidence);
    verdict.clean_drain = verdict.completion != Completion::none && evidence.drain_accepted
        && evidence.error_buffers == 0 && evidence.output_error_buffers == 0 && !evidence.timed_out;
    verdict.diagnostic = evidence.idle_ms < evidence.qualifying_idle_ms;
    const auto count = [](std::uint64_t value) { return std::to_string(value); };
    const IdentityCheck identities = check_identities(evidence.queued_ids, evidence.returned_ids);
    verdict.integrity = evidence.io_failures;
    if (evidence.error_buffers > 0) {
        verdict.integrity.push_back("decoder returned " + count(evidence.error_buffers) + " CAPTURE buffer(s) flagged ERROR");
    }
    if (evidence.output_error_buffers > 0) {
        verdict.integrity.push_back("decoder returned " + count(evidence.output_error_buffers)
                                    + " OUTPUT buffer(s) flagged ERROR");
    }
    for (const std::uint64_t id : identities.repeated) {
        const auto times = std::count(evidence.returned_ids.begin(), evidence.returned_ids.end(), id);
        verdict.integrity.push_back("picture timestamp " + count(id) + " was returned "
                                    + count(static_cast<std::uint64_t>(times)) + " times");
    }
    if (!identities.unknown.empty()) {
        verdict.integrity.push_back(count(identities.unknown.size())
                                    + " picture(s) carry a timestamp no access unit was queued with, first "
                                    + count(identities.unknown.front()));
    }
    if (evidence.pictures > evidence.expected()) {
        verdict.integrity.push_back("more pictures than expected: " + count(evidence.pictures) + " of "
                                    + count(evidence.expected()));
    }
    verdict.failures = verdict.integrity;
    // A failure of this decode, but not integrity: a method that does not flush
    // withholds a one-picture clip's only picture.
    if (evidence.pictures == 0) {
        verdict.failures.push_back("no picture was decoded (" + count(evidence.aus_queued) + " of "
                                   + count(evidence.aus_total) + " access units queued)");
    }
    if (evidence.drain_issued && !evidence.drain_accepted) {
        verdict.failures.push_back("the decoder refused the drain request");
    }
    if (verdict.diagnostic) {
        verdict.incomplete.push_back("diagnostic run: the idle bound of " + count(evidence.idle_ms)
                                     + " ms is below the qualifying " + count(evidence.qualifying_idle_ms) + " ms");
    }
    if (evidence.aus_queued < evidence.aus_total) {
        verdict.incomplete.push_back("only " + count(evidence.aus_queued) + " of " + count(evidence.aus_total)
                                     + " access units were accepted");
    }
    const auto independent = evidence.independent_pictures();
    if (!independent) {
        verdict.incomplete.push_back("no independent picture count (neither clip generation nor a software decode)");
    } else {
        if (evidence.generated_pictures && evidence.reference_pictures
            && *evidence.generated_pictures != *evidence.reference_pictures) {
            verdict.incomplete.push_back("independent picture counts disagree: clip generation "
                                         + count(*evidence.generated_pictures) + ", software decode "
                                         + count(*evidence.reference_pictures));
        }
        if (evidence.splitter_pictures != *independent) {
            verdict.incomplete.push_back("the probe's splitter found " + count(evidence.splitter_pictures)
                                         + " access units with a picture, " + evidence.independent_source() + " says "
                                         + count(*independent));
        }
    }
    if (!verdict.enough_pictures) {
        verdict.incomplete.push_back("fewer pictures than requested: " + count(evidence.pictures) + " decoded, "
                                     + count(evidence.requested) + " requested");
    }
    if (evidence.pictures < evidence.expected()) {
        verdict.incomplete.push_back("pictures missing: " + count(evidence.pictures) + " of "
                                     + count(evidence.expected()) + " expected from the clip");
    }
    if (!identities.missing.empty()) {
        verdict.incomplete.push_back("no picture carried the timestamp of " + count(identities.missing.size())
                                     + " queued access unit(s), first " + count(identities.missing.front()));
    }
    if (verdict.completion == Completion::all_pictures_then_idle || verdict.completion == Completion::short_idle) {
        verdict.notes.push_back("completed WITHOUT V4L2_BUF_FLAG_LAST: all " + count(evidence.expected())
                                + " expected pictures (each timestamp once, count from " + evidence.independent_source()
                                + ") and all OUTPUT buffers came back, "
                                + (evidence.eos_event ? "V4L2_EVENT_EOS arrived" : "no V4L2_EVENT_EOS") + ", then "
                                + count(evidence.quiet_ms) + " ms without progress");
    } else if (verdict.completion == Completion::none) {
        std::string why;
        const auto add = [&why](const char* text) { why += (why.empty() ? "" : " and ") + std::string{text}; };
        if (!evidence.drain_issued) {
            add(evidence.capture_streamed ? "no drain was issued" : "CAPTURE never started streaming, so no drain was issued");
        } else if (!evidence.last_seen) {
            add("CAPTURE never returned V4L2_BUF_FLAG_LAST");
        }
        if (evidence.last_seen && (!evidence.drain_accepted || evidence.unsolicited_last)) {
            add("CAPTURE returned a LAST that is not the drain's (no accepted request before it, or a SOURCE_CHANGE)");
        }
        if (evidence.source_change_while_streaming) {
            add("a SOURCE_CHANGE while CAPTURE was streaming, which the probe does not renegotiate");
        }
        if (!evidence.outputs_back) {
            add("OUTPUT buffers were still outstanding");
        }
        if (!evidence.io_failures.empty()) {
            add("V4L2 I/O failed");
        }
        if (why.empty()) {
            add("the time limit ended the decode");
        }
        verdict.incomplete.push_back("drain incomplete: " + why
                                     + (evidence.timed_out ? " (time limit reached)" : " (idle bound reached)"));
    }
    return verdict;
}

// A drain method is selected for the measured decode only after its request was
// accepted, the drain was clean and every independently expected picture came
// back exactly once. LAST alone is never enough.
inline bool selects_drain(const DecodeVerdict& verdict) {
    return verdict.clean_drain && verdict.all_expected_pictures;
}

// Probe exit codes. 2 is kept for setup errors (die()). 1 is for something the
// decoder or the restart did wrong (ERROR buffer, I/O failure, wrong, repeated
// or extra pictures, failed pixel gate, SOURCE_CHANGE or moved allocations after
// the restart); 3 is for anything missing or unfinished in either decode,
// including a picture lost after the restart.
constexpr int kExitComplete = 0;
constexpr int kExitFailed = 1;
constexpr int kExitIncomplete = 3;
constexpr int kExitDecodeOnly = 4; // everything decoded, but no pixel was checked

struct Outcome {
    int status{};
    const char* name{};
};

inline Outcome outcome_of(bool failed, bool diagnostic, bool incomplete, bool decode_only) {
    if (failed) {
        return {kExitFailed, "failed"};
    }
    if (diagnostic) {
        return {kExitIncomplete, "diagnostic"};
    }
    if (incomplete) {
        return {kExitIncomplete, "incomplete"};
    }
    if (decode_only) {
        return {kExitDecodeOnly, "decode_only"};
    }
    return {kExitComplete, "complete"};
}

// §8 "measured first" as one verdict: both decodes must themselves be complete
// (so no ERROR buffer and a cleanly finished drain in either phase), with no
// SOURCE_CHANGE after the restart, the same allocations for
// every plane of every index (re-observed), every output from a recorded
// buffer, and a pixel pass on it.
struct RestartEvidence {
    bool restarted{};
    DecodeVerdict before; // the decode that was drained before the restart
    DecodeVerdict decode; // of the decode after the restart
    unsigned source_changes_after_restart{};
    bool identities_match{};
    bool output_from_unrecorded_buffer{};
    bool pixels_checked{}; // there was a reference to compare with
    bool any_pixel_pass{};
};

struct RestartVerdict {
    std::vector<std::string> failures;   // the restart did not behave
    std::vector<std::string> incomplete; // it could not be judged completely
    bool pixels_checked{};
    [[nodiscard]] bool pass() const { return failures.empty() && incomplete.empty() && pixels_checked; }
    // Every unmet condition, named; empty means the restart evidence passes.
    [[nodiscard]] std::vector<std::string> reasons() const {
        std::vector<std::string> all = failures;
        all.insert(all.end(), incomplete.begin(), incomplete.end());
        if (!pixels_checked) {
            all.emplace_back("no pixel check: there is no reference for the decode after the restart");
        }
        return all;
    }
};

// Both phases drained cleanly: the one before the restart and the one after.
inline bool restart_drains_clean(const RestartEvidence& evidence) {
    return evidence.before.clean_drain && evidence.decode.clean_drain;
}

inline RestartVerdict assess_restart(const RestartEvidence& evidence) {
    RestartVerdict verdict;
    verdict.pixels_checked = evidence.pixels_checked;
    if (!evidence.restarted) {
        verdict.incomplete.emplace_back("the restart did not happen");
        return verdict;
    }
    verdict.failures = evidence.decode.failures;
    verdict.incomplete = evidence.decode.incomplete;
    if (!evidence.before.complete()) {
        verdict.incomplete.emplace_back("the decode before the restart was not complete");
    }
    if (!restart_drains_clean(evidence)) {
        verdict.incomplete.emplace_back(
            "both drains must be clean: request accepted, no ERROR buffer on either queue and no time limit, "
            "before and after");
    }
    if (evidence.decode.completion == Completion::none && verdict.incomplete.empty()) {
        verdict.incomplete.emplace_back("the drain after the restart did not complete");
    }
    if (evidence.source_changes_after_restart != 0) {
        verdict.failures.emplace_back("SOURCE_CHANGE after the restart");
    }
    if (!evidence.identities_match) {
        verdict.failures.emplace_back("per-index, per-plane allocation identities changed");
    }
    if (evidence.output_from_unrecorded_buffer) {
        verdict.failures.emplace_back("output came from an unrecorded buffer");
    }
    if (evidence.pixels_checked && !evidence.any_pixel_pass) {
        (evidence.decode.enough_pictures ? verdict.failures : verdict.incomplete)
            .emplace_back("no candidate passed the pixel gate after the restart");
    }
    return verdict;
}

// ---- matching sampled pixels -------------------------------------------------

inline std::uint64_t fnv1a64(const std::uint8_t* data, std::size_t size, std::uint64_t hash = 0xcbf29ce484222325ULL) {
    for (std::size_t i = 0; i < size; ++i) {
        hash = (hash ^ data[i]) * 0x00000100000001b3ULL;
    }
    return hash;
}

// One successfully sampled picture.
struct PixelSample {
    unsigned frame{};     // display position in the clip
    std::uint32_t index{}; // CAPTURE buffer it came from
    std::uint64_t hash{};
    friend bool operator==(const PixelSample&, const PixelSample&) = default;
};

// One (modifier, pitch) candidate's sampled pixels.
struct ImportRecord {
    bool has_modifier{};
    std::uint64_t modifier{};
    std::uint32_t pitch{};
    unsigned attempts{};
    std::vector<PixelSample> samples; // one per successful import
    [[nodiscard]] bool complete() const { return attempts > 0 && samples.size() == attempts; }
};

inline unsigned distinct_indices(const std::vector<PixelSample>& samples) {
    std::vector<std::uint32_t> indices;
    for (const PixelSample& sample : samples) {
        if (std::find(indices.begin(), indices.end(), sample.index) == indices.end()) {
            indices.push_back(sample.index);
        }
    }
    return static_cast<unsigned>(indices.size());
}

// What a set of samples has to cover before "these match" is worth saying.
struct SampleScope {
    unsigned frames{};        // sampled frames needed (the whole planned set)
    unsigned indices_total{}; // CAPTURE buffers granted: every one must be seen
};

// Empty: the record covers the scope; otherwise why it does not.
inline std::string scope_shortfall(const ImportRecord& record, const SampleScope& scope) {
    if (scope.frames == 0 || record.samples.size() < scope.frames) {
        return "sampled " + std::to_string(record.samples.size()) + " of the " + std::to_string(scope.frames)
            + " frames needed";
    }
    const unsigned covered = distinct_indices(record.samples);
    if (scope.indices_total == 0 || covered < scope.indices_total) {
        return "covered " + std::to_string(covered) + " of " + std::to_string(scope.indices_total) + " CAPTURE indices";
    }
    return {};
}

enum class PitchEffect {
    untested,
    matching,      // every imported pitch gave the same sampled pixels over the whole scope
    pixels_differ, // conclusive on any sample
};

inline const char* pitch_effect_name(PitchEffect effect) {
    switch (effect) {
    case PitchEffect::matching: return "matching_sampled_pixels";
    case PitchEffect::pixels_differ: return "pixels_differ";
    case PitchEffect::untested: break;
    }
    return "untested";
}

struct PitchFinding {
    bool has_modifier{};
    std::uint64_t modifier{};
    PitchEffect effect{PitchEffect::untested};
    std::vector<std::uint32_t> compared; // pitches that imported every sampled frame
    std::vector<std::uint32_t> failed;   // pitches with an import failure
    unsigned frames{}, indices{};
    std::string untested_reason;
};

// Per modifier: did the pitch passed to EGL change what was sampled? A match is
// about those samples only, not about the layouts being equivalent.
inline std::vector<PitchFinding> pitch_findings(const std::vector<ImportRecord>& records, const SampleScope& scope) {
    std::vector<PitchFinding> findings;
    std::vector<const ImportRecord*> first;
    for (const ImportRecord& record : records) {
        std::size_t index = 0;
        while (index < findings.size()
               && !(findings[index].has_modifier == record.has_modifier && findings[index].modifier == record.modifier)) {
            ++index;
        }
        if (index == findings.size()) {
            PitchFinding finding;
            finding.has_modifier = record.has_modifier;
            finding.modifier = record.modifier;
            findings.push_back(finding);
            first.push_back(nullptr);
        }
        PitchFinding& finding = findings[index];
        if (!record.complete()) {
            if (record.attempts > 0) {
                finding.failed.push_back(record.pitch);
            }
            continue;
        }
        finding.compared.push_back(record.pitch);
        if (first[index] == nullptr) {
            first[index] = &record;
            finding.frames = static_cast<unsigned>(record.samples.size());
            finding.indices = distinct_indices(record.samples);
        } else if (record.samples != first[index]->samples) {
            finding.effect = PitchEffect::pixels_differ;
        }
    }
    for (std::size_t i = 0; i < findings.size(); ++i) {
        PitchFinding& finding = findings[i];
        if (finding.effect == PitchEffect::pixels_differ) {
            continue;
        }
        if (finding.compared.size() < 2) {
            finding.untested_reason = "fewer than two pitches imported every sampled frame";
        } else if (const std::string shortfall = scope_shortfall(*first[i], scope); !shortfall.empty()) {
            finding.untested_reason = shortfall;
        } else {
            finding.effect = PitchEffect::matching;
        }
    }
    return findings;
}

// Candidates grouped by matching sampled pixels over the same frames: members
// of one class are counted as one result. A candidate with an import failure,
// or whose samples do not cover the scope, belongs to no class (-1).
inline std::vector<int> matching_classes(const std::vector<ImportRecord>& records, const SampleScope& scope) {
    std::vector<int> classes(records.size(), -1);
    std::vector<std::size_t> representatives;
    for (std::size_t i = 0; i < records.size(); ++i) {
        if (!records[i].complete() || !scope_shortfall(records[i], scope).empty()) {
            continue;
        }
        std::size_t match = 0;
        while (match < representatives.size() && records[representatives[match]].samples != records[i].samples) {
            ++match;
        }
        if (match == representatives.size()) {
            representatives.push_back(i);
        }
        classes[i] = static_cast<int>(match);
    }
    return classes;
}

// The planned sweep: the first `leading` frames (the selection gate), then
// frames spread over the checked range up to its last one, and any frame from
// a CAPTURE index not sampled yet.
inline bool planned_sweep_frame(unsigned frame, unsigned leading, unsigned checked) {
    if (frame >= checked) {
        return false;
    }
    const unsigned stride = std::max(1U, checked / 8U);
    return frame < leading || frame % stride == 0 || frame + 1 == checked;
}

inline unsigned planned_sweep_frames(unsigned leading, unsigned checked) {
    unsigned count = 0;
    for (unsigned frame = 0; frame < checked; ++frame) {
        count += planned_sweep_frame(frame, leading, checked) ? 1U : 0U;
    }
    return count;
}

inline std::string json_string(std::string_view text) {
    std::string out = "\"";
    for (const char c : text) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\t': out += "\\t"; break;
        default:
            if (static_cast<unsigned char>(c) < 0x20) {
                char escaped[8];
                std::snprintf(escaped, sizeof escaped, "\\u%04x", static_cast<unsigned>(static_cast<unsigned char>(c)));
                out += escaped;
            } else {
                out += c;
            }
        }
    }
    return out + "\"";
}

inline std::string json_number(double value) {
    if (std::isinf(value)) {
        return "\"inf\"";
    }
    if (std::isnan(value)) {
        return "null";
    }
    char text[32];
    std::snprintf(text, sizeof text, "%.3f", value);
    return text;
}

inline std::string hex64(std::uint64_t value) {
    char text[24];
    std::snprintf(text, sizeof text, "0x%016llx", static_cast<unsigned long long>(value));
    return text;
}

inline std::optional<std::uint64_t> parse_u64(std::string_view text) {
    if (text.empty()) {
        return std::nullopt;
    }
    int base = 10;
    if (text.starts_with("0x") || text.starts_with("0X")) {
        text.remove_prefix(2);
        base = 16;
    }
    std::uint64_t value = 0;
    for (const char c : text) {
        unsigned digit = 0;
        if (c >= '0' && c <= '9') {
            digit = static_cast<unsigned>(c - '0');
        } else if (base == 16 && c >= 'a' && c <= 'f') {
            digit = static_cast<unsigned>(c - 'a' + 10);
        } else if (base == 16 && c >= 'A' && c <= 'F') {
            digit = static_cast<unsigned>(c - 'A' + 10);
        } else {
            return std::nullopt;
        }
        if (value > (std::numeric_limits<std::uint64_t>::max() - digit) / static_cast<unsigned>(base)) {
            return std::nullopt;
        }
        value = value * static_cast<unsigned>(base) + digit;
    }
    return value;
}

} // namespace aa::gpu_probe
