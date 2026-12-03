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
            units.push_back(AccessUnit{with_start_code, nal.end, false});
            have_vcl = false;
        }
        units.back().end = nal.end;
        if (nal.vcl) {
            have_vcl = true;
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

// §8 "measured first" as one verdict: the restart is evidence only with a
// complete drain and no timeout, no SOURCE_CHANGE after the restart, the
// same per-index allocations (re-observed), every output from a recorded
// buffer, the requested number of pictures, and a pixel pass on them. Both
// phases must also drain cleanly: STOP accepted and no CAPTURE buffer flagged
// V4L2_BUF_FLAG_ERROR (an errored buffer, even an errored LAST, is never
// evidence, and pixel comparisons skip it).
struct RestartEvidence {
    bool restarted{};
    bool last_seen{};
    bool outputs_back{};
    bool timed_out{};
    unsigned source_changes_after_restart{};
    bool identities_match{};
    bool output_from_unrecorded_buffer{};
    unsigned pictures{};
    unsigned requested{};
    bool any_pixel_pass{};
    unsigned error_buffers{};       // after the restart
    bool stop_failed{};             // after the restart
    unsigned first_error_buffers{}; // the original drain
    bool first_stop_failed{};
    bool first_timed_out{};
};

inline bool restart_drains_clean(const RestartEvidence& evidence) {
    return evidence.error_buffers == 0 && !evidence.stop_failed && evidence.first_error_buffers == 0
        && !evidence.first_stop_failed && !evidence.first_timed_out;
}

inline bool restart_evidence_pass(const RestartEvidence& evidence) {
    return evidence.restarted && evidence.last_seen && evidence.outputs_back && !evidence.timed_out
        && evidence.source_changes_after_restart == 0 && evidence.identities_match
        && !evidence.output_from_unrecorded_buffer && evidence.requested > 0
        && evidence.pictures >= evidence.requested && evidence.any_pixel_pass && restart_drains_clean(evidence);
}

// Buffer index -> (inode, allocation size), observed by a fresh EXPBUF + fstat.
using IdentityMap = std::map<std::uint32_t, std::pair<std::uint64_t, std::uint64_t>>;

inline bool same_identities(const IdentityMap& before, const IdentityMap& after) {
    return !before.empty() && before == after;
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
