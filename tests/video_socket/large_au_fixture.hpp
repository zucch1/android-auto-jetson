// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/protocol/Protocol.hpp>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

namespace aa::videotest {

// Required PR 3 (#85, docs/gpu-video.md §13) fixture sizes.
inline constexpr std::size_t kLargeAu600KiB = 600UL * 1024UL;
inline constexpr std::size_t kLargeAu1080pMinBytes = 728UL * 1024UL;
inline constexpr std::size_t kLargeAu1440pMinBytes = 863UL * 1024UL;

struct ParsedAnnexB final {
    std::vector<std::uint8_t> nal_types{};
    std::size_t filler_nals{};
    std::size_t filler_bytes{};
    bool starts_with_start_code{};
    bool has_vps{};
    bool has_sps{};
    bool has_pps{};
    bool has_key_slice{};
    bool valid_filler_rbsp{true};
    bool ok{};
};

inline std::filesystem::path media_fixtures_dir() {
    return std::filesystem::path{__FILE__}.parent_path().parent_path() / "fixtures" / "media";
}

inline std::vector<std::uint8_t> load_media_fixture(const std::string& filename) {
    const auto path = media_fixtures_dir() / filename;
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        throw std::runtime_error("missing media fixture: " + path.string());
    }
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

inline std::vector<std::uint8_t> load_base_keyframe(protocol::VideoCodec codec) {
    switch (codec) {
    case protocol::VideoCodec::h264:
        return load_media_fixture("h264_1080p60_gray_1f.h264");
    case protocol::VideoCodec::h265:
        return load_media_fixture("h265_1440p60_gray_1f.hevc");
    case protocol::VideoCodec::vp9:
    case protocol::VideoCodec::av1:
        break;
    }
    throw std::invalid_argument("unsupported codec for Annex-B filler padding");
}

// Deterministically pads a real Annex-B keyframe to exact `target_bytes` by
// appending a single spec-compliant Filler Data NAL unit:
//   - H.264 (ITU-T H.264 §7.3.2.7): 00 00 00 01 0C [0xFF * N] 80
//   - H.265 (ITU-T H.265 §7.3.2.8): 00 00 00 01 4C 01 [0xFF * N] 80
// 0xFF payload bytes never trigger start-code emulation, so no emulation
// prevention bytes are needed and the resulting byte length is exact.
inline std::vector<std::uint8_t> pad_keyframe_with_filler_nal(
    std::span<const std::uint8_t> base,
    protocol::VideoCodec codec,
    std::size_t target_bytes) {
    const std::size_t header_and_trail =
        (codec == protocol::VideoCodec::h264) ? 6U : 7U;
    if (codec != protocol::VideoCodec::h264 && codec != protocol::VideoCodec::h265) {
        throw std::invalid_argument("Annex-B filler padding supports H.264 and H.265");
    }
    if (target_bytes < base.size() + header_and_trail) {
        throw std::invalid_argument("target_bytes too small for base keyframe + filler NAL");
    }
    std::vector<std::uint8_t> out;
    out.reserve(target_bytes);
    out.insert(out.end(), base.begin(), base.end());
    out.push_back(0x00U);
    out.push_back(0x00U);
    out.push_back(0x00U);
    out.push_back(0x01U);
    if (codec == protocol::VideoCodec::h264) {
        out.push_back(0x0CU); // nal_unit_type = 12 (Filler data)
    } else {
        out.push_back(0x4CU); // nal_unit_type = 38 (FD_NUT), nuh_layer_id = 0
        out.push_back(0x01U); // nuh_temporal_id_plus1 = 1
    }
    const std::size_t ff_count = target_bytes - base.size() - header_and_trail;
    out.insert(out.end(), ff_count, 0xFFU);
    out.push_back(0x80U); // rbsp_trailing_bits()
    return out;
}

inline std::vector<std::uint8_t> make_padded_keyframe(protocol::VideoCodec codec,
                                                      std::size_t target_bytes) {
    const auto base = load_base_keyframe(codec);
    return pad_keyframe_with_filler_nal(base, codec, target_bytes);
}

inline std::vector<std::byte> to_std_bytes(std::span<const std::uint8_t> src) {
    std::vector<std::byte> out;
    out.reserve(src.size());
    for (const auto b : src) {
        out.push_back(static_cast<std::byte>(b));
    }
    return out;
}

inline ParsedAnnexB parse_and_verify_annex_b(std::span<const std::uint8_t> data,
                                             protocol::VideoCodec codec) {
    ParsedAnnexB result{};
    if (data.size() < 4) {
        return result;
    }
    auto find_start_code = [&](std::size_t from, std::size_t& sc_len) -> std::size_t {
        for (std::size_t i = from; i + 2 < data.size(); ++i) {
            if (data[i] == 0x00U && data[i + 1] == 0x00U) {
                if (data[i + 2] == 0x01U) {
                    sc_len = 3;
                    return i;
                }
                if (i + 3 < data.size() && data[i + 2] == 0x00U && data[i + 3] == 0x01U) {
                    sc_len = 4;
                    return i;
                }
            }
        }
        return data.size();
    };

    std::size_t sc_len = 0;
    std::size_t pos = find_start_code(0, sc_len);
    result.starts_with_start_code = (pos == 0);
    if (!result.starts_with_start_code) {
        return result;
    }

    while (pos < data.size()) {
        const std::size_t nal_start = pos + sc_len;
        std::size_t next_sc_len = 0;
        const std::size_t next_pos = find_start_code(nal_start, next_sc_len);
        const std::size_t nal_len = next_pos - nal_start;
        if (codec == protocol::VideoCodec::h264) {
            if (nal_len < 1) {
                return result;
            }
            const std::uint8_t nal_type = static_cast<std::uint8_t>(data[nal_start] & 0x1FU);
            result.nal_types.push_back(nal_type);
            if (nal_type == 7U) { result.has_sps = true; }
            if (nal_type == 8U) { result.has_pps = true; }
            if (nal_type == 5U) { result.has_key_slice = true; }
            if (nal_type == 12U) {
                ++result.filler_nals;
                result.filler_bytes += sc_len + nal_len;
                const auto rbsp = data.subspan(nal_start + 1, nal_len - 1);
                if (rbsp.empty() || rbsp.back() != 0x80U) {
                    result.valid_filler_rbsp = false;
                } else {
                    for (std::size_t k = 0; k + 1 < rbsp.size(); ++k) {
                        if (rbsp[k] != 0xFFU) {
                            result.valid_filler_rbsp = false;
                            break;
                        }
                    }
                }
            }
        } else if (codec == protocol::VideoCodec::h265) {
            if (nal_len < 2) {
                return result;
            }
            const std::uint8_t nal_type = static_cast<std::uint8_t>((data[nal_start] >> 1U) & 0x3FU);
            result.nal_types.push_back(nal_type);
            if (nal_type == 32U) { result.has_vps = true; }
            if (nal_type == 33U) { result.has_sps = true; }
            if (nal_type == 34U) { result.has_pps = true; }
            if (nal_type >= 16U && nal_type <= 21U) { result.has_key_slice = true; }
            if (nal_type == 38U) {
                ++result.filler_nals;
                result.filler_bytes += sc_len + nal_len;
                const auto rbsp = data.subspan(nal_start + 2, nal_len - 2);
                if (rbsp.empty() || rbsp.back() != 0x80U) {
                    result.valid_filler_rbsp = false;
                } else {
                    for (std::size_t k = 0; k + 1 < rbsp.size(); ++k) {
                        if (rbsp[k] != 0xFFU) {
                            result.valid_filler_rbsp = false;
                            break;
                        }
                    }
                }
            }
        } else {
            return result;
        }
        pos = next_pos;
        sc_len = next_sc_len;
    }

    const bool headers_ok =
        (codec == protocol::VideoCodec::h264) ? (result.has_sps && result.has_pps)
                                              : (result.has_vps && result.has_sps && result.has_pps);
    result.ok = result.starts_with_start_code && headers_ok && result.has_key_slice &&
                result.valid_filler_rbsp;
    return result;
}

} // namespace aa::videotest
