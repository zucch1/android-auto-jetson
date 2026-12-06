// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/consumer/gpu/FrameDescriptor.hpp>
#include <aa/protocol/Protocol.hpp>

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace aa::consumer::gpu {

// What an Annex-B H.264 or H.265 sequence parameter set says that the GPU path
// needs: the coded and visible size, the bit depth and the VUI colour. The
// V4L2 colour fields of the decoder are not used: the stream is the source
// (docs/gpu-video.md §3 "Colour"; on the CPU adapter the NVIDIA decoder's caps
// disagreed with the stream, #279).
struct SequenceInfo final {
    std::uint32_t coded_width{};
    std::uint32_t coded_height{};
    Rect visible{};
    std::uint8_t bit_depth{8};
    std::uint8_t profile_idc{};
    std::uint8_t level_idc{};
    SignalledColour colour{};
    // Output order, for the decoder input mode (docs/gpu-video.md §8 "Decoder
    // input mode"). H.264 pic_order_cnt_type; none for H.265.
    std::optional<std::uint8_t> poc_type{};
    // The reorder depth the SPS states: H.264 VUI max_num_reorder_frames
    // (only with bitstream_restriction), H.265 sps_max_num_reorder_pics of
    // the highest sub-layer. None when absent, cut short or out of range.
    std::optional<std::uint32_t> max_num_reorder{};

    [[nodiscard]] friend bool operator==(const SequenceInfo&, const SequenceInfo&) = default;
};

// True only when the SPS proves that pictures come out in decode order, so
// the decoder may skip its reorder buffer: H.264 profile_idc 66 (baseline, no
// B slices), POC type 2, or max_num_reorder_frames 0; H.265
// sps_max_num_reorder_pics 0. Anything unproven is false.
[[nodiscard]] bool never_reorders(protocol::VideoCodec codec, const SequenceInfo& sequence) noexcept;

struct AccessUnitInfo final {
    bool has_picture{};   // a VCL NAL: one output picture is expected
    bool random_access{}; // H.264 IDR slice; H.265 IRAP
    bool has_vps{};       // H.265 only
    bool has_sps{};
    bool has_pps{};
    // From the SPS the AU's slices reference; without that proof (or without
    // slices), from the last SPS in the AU.
    std::optional<SequenceInfo> sequence{};
    // The VPS, SPS and PPS NALs (header included, trailing zeros removed), the
    // latest definition of each ID only: the decoder configuration an AU leaves
    // behind (§8 "In-stream configuration change").
    std::vector<std::vector<std::uint8_t>> parameter_sets{};
    // A present SPS that does not parse, or is outside v1 (4:2:0 only).
    std::optional<std::string> error{};

    // Every slice's PPS, that PPS's SPS and (H.265) that SPS's VPS appear in
    // this AU ahead of the slice. False without slices, for slice types or
    // headers that cannot be followed, and for a start code without a whole NAL
    // header. A decoder would silently use a set with the same ID left over
    // from an earlier stream, such as the known IDR's.
    bool references_resolved{};

    // Carries every parameter set a decoder needs to start here: SPS and PPS,
    // and for H.265 the VPS; when it has a picture, exactly the ones its
    // slices reference.
    [[nodiscard]] bool self_configuring(protocol::VideoCodec codec) const noexcept {
        return has_sps && has_pps && (codec != protocol::VideoCodec::h265 || has_vps)
            && (!has_picture || references_resolved);
    }
};

// H.264 and H.265 only; any other codec gives an `error`.
[[nodiscard]] AccessUnitInfo inspect_access_unit(protocol::VideoCodec codec,
                                                 std::span<const std::uint8_t> annex_b);

} // namespace aa::consumer::gpu
