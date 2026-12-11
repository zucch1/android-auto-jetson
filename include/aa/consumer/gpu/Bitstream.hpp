// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/consumer/gpu/FrameDescriptor.hpp>
#include <aa/protocol/Protocol.hpp>

#include <cstdint>
#include <map>
#include <optional>
#include <set>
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

    [[nodiscard]] friend bool operator==(const SequenceInfo&, const SequenceInfo&) = default;
};

// What the referenced SPS states about output order and references, as read:
// for the gpu_open record, not a verdict (that is DpbVerdict).
struct SpsOrder final {
    std::optional<std::uint8_t> poc_type{}; // H.264 pic_order_cnt_type; none for H.265
    // H.264 VUI max_num_reorder_frames (only with bitstream_restriction),
    // H.265 sps_max_num_reorder_pics of the highest sub-layer. None when
    // absent, cut short or out of range.
    std::optional<std::uint32_t> max_num_reorder{};
    // H.264 max_num_ref_frames; H.265 sps_max_dec_pic_buffering_minus1 of the
    // highest sub-layer.
    std::optional<std::uint32_t> max_references{};
};

// Whether the decoder may skip its decoded picture buffer (docs/gpu-video.md
// §8 "Decoder input mode"), validated apart from geometry and colour: a stream
// those accept can still be `unproven` here. Ordered from the weakest, so the
// verdict of several parameter sets is the smallest of theirs.
enum class DpbVerdict : std::uint8_t {
    unproven,           // any doubt: no SPS, or one damaged, cut short, out of range or not read whole
    may_reorder,        // nothing proves that pictures come out in decode order
    several_references, // decode order, but more than one reference picture
    skippable,          // decode order and at most one reference picture
};
[[nodiscard]] const char* dpb_verdict_name(DpbVerdict verdict) noexcept;

// How an access unit's bytes divide into pictures. In complete-frame mode only
// `whole` may go into a decoder buffer: the others decode wrong with no error.
enum class PictureFraming : std::uint8_t {
    whole,            // at most one picture, from its first slice on
    continuation,     // starts inside a picture or a NAL: part of it was in an earlier unit
    several_pictures, // a second picture starts, or slices follow a delimiter behind a picture
};

// The H.264 slice-header fields of the parameter sets a stream has defined so
// far: what the first-slice-of-a-picture rule (H.264 §7.4.1.2.4) needs to read
// frame_num and the picture order count from a slice of a unit that carries no
// parameter sets of its own. One per stream, kept by the caller and given to
// every inspect_access_unit() call; without it only the parameter sets of the
// unit itself are known, and the rule falls back to first_mb_in_slice (below).
struct SliceContext final {
    struct Sps final {
        std::uint8_t frame_num_bits{};
        std::uint8_t poc_type{};
        std::uint8_t poc_lsb_bits{};
        bool delta_always_zero{};
    };
    struct Pps final {
        std::uint32_t sps_id{};
        bool bottom_poc_present{}; // bottom_field_pic_order_in_frame_present_flag
        // redundant_pic_cnt_present_flag, or slice groups (not followed): redundant
        // slices, which repeat a picture's macroblocks, may be there.
        bool redundant_slices{};
        // redundant_pic_cnt_present_flag itself, known only without slice groups:
        // every slice header then has redundant_pic_cnt behind the picture order.
        bool redundant_pic_cnt_present{};
    };
    std::map<std::uint32_t, Sps> sps;
    std::map<std::uint32_t, Pps> pps;
};

struct AccessUnitInfo final {
    bool has_picture{};   // a VCL NAL: one output picture is expected
    bool random_access{}; // H.264 IDR slice; H.265 IRAP
    bool has_vps{};       // H.265 only
    bool has_sps{};
    bool has_pps{};
    // From the SPS the AU's slices reference; without that proof (or without
    // slices), from the last SPS in the AU.
    std::optional<SequenceInfo> sequence{};
    SpsOrder order{}; // of the same SPS as `sequence`
    // Over every SPS (and, H.265, PPS) in the AU, not only the referenced one:
    // later slices may use any of them without a change of configuration.
    DpbVerdict dpb{DpbVerdict::unproven};
    // Whether the unit's slices are one picture; says nothing about slices
    // missing from its end, which only the next unit shows. H.264 follows
    // §7.4.1.2.4 (a change of frame_num, PPS, reference-ness, picture order
    // count, IDR-ness or idr_pic_id starts a picture), so Baseline arbitrary
    // slice order (first_mb_in_slice 40, then 0) is one picture, and so is a
    // redundant slice (redundant_pic_cnt above 0) on another PPS. A unit is a
    // `continuation` when its first picture has no slice at macroblock 0 (H.265:
    // no first_slice_segment_in_pic_flag). Without the headers of its slices
    // (parameter sets never seen) a second slice at macroblock 0 starts a picture.
    PictureFraming framing{PictureFraming::whole};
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
    // The PPS IDs the unit's slices name, whether or not this unit defines them
    // (#316: a decoder handle must know each, with its SPS, before the unit is
    // queued to it).
    std::set<std::uint32_t> slice_pps{};

    // Carries every parameter set a decoder needs to start here: SPS and PPS,
    // and for H.265 the VPS; when it has a picture, exactly the ones its
    // slices reference.
    [[nodiscard]] bool self_configuring(protocol::VideoCodec codec) const noexcept {
        return has_sps && has_pps && (codec != protocol::VideoCodec::h265 || has_vps)
            && (!has_picture || references_resolved);
    }
};

// H.264 and H.265 only; any other codec gives an `error`. `context` (H.264) is
// read and updated with the unit's parameter sets.
[[nodiscard]] AccessUnitInfo inspect_access_unit(protocol::VideoCodec codec, std::span<const std::uint8_t> annex_b,
                                                 SliceContext* context = nullptr);

// The PPS IDs of `parameter_sets` (NALs, header included, as in
// AccessUnitInfo::parameter_sets) whose SPS, and for H.265 that SPS's VPS, is
// among them too: the IDs a decoder configured with exactly these sets can
// decode a slice of. Order inside the list does not matter.
[[nodiscard]] std::set<std::uint32_t> usable_pps(protocol::VideoCodec codec,
                                                 const std::vector<std::vector<std::uint8_t>>& parameter_sets);

} // namespace aa::consumer::gpu
