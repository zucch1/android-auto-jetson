// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/consumer/gpu/VideoPath.hpp>

#include <array>
#include <cstdint>
#include <optional>
#include <span>

namespace aa::consumer::gpu {

// DRM fourcc codes are four ASCII bytes, little-endian (public Linux UAPI
// convention, drm_fourcc.h). Only the two formats §3 allows are named.
constexpr std::uint32_t fourcc_code(char a, char b, char c, char d) noexcept {
    return static_cast<std::uint32_t>(static_cast<unsigned char>(a))
        | (static_cast<std::uint32_t>(static_cast<unsigned char>(b)) << 8U)
        | (static_cast<std::uint32_t>(static_cast<unsigned char>(c)) << 16U)
        | (static_cast<std::uint32_t>(static_cast<unsigned char>(d)) << 24U);
}
inline constexpr std::uint32_t kFourccNv12 = fourcc_code('N', 'V', '1', '2');
inline constexpr std::uint32_t kFourccP010 = fourcc_code('P', '0', '1', '0');
// DRM_FORMAT_MOD_INVALID: "no modifier known". Never a valid layout.
inline constexpr std::uint64_t kModifierInvalid = 0x00ffffffffffffffULL;

// §3: where the modifier came from. `reported` is a per-allocation value from
// the route itself; `qualified` comes from an owner-approved allowlist entry.
enum class LayoutSource : std::uint8_t { reported, qualified };

enum class ColourMatrix : std::uint8_t { unspecified, bt601, bt709, bt2020, other };
enum class ColourRange : std::uint8_t { unspecified, limited, full };
// Chroma sample position of 4:2:0. `left` is H.264/H.265's default
// (chroma_sample_loc_type 0): co-sited horizontally, centred vertically.
enum class ChromaSiting : std::uint8_t { unspecified, left, center, top_left, other };
enum class ColourTransfer : std::uint8_t { unspecified, sdr, pq, hlg, other };
enum class ColourPrimaries : std::uint8_t { unspecified, bt601, bt709, bt2020, other };

// What the stream signalled (parser caps or V4L2 G_FMT, never the NVIDIA
// colour field).
struct SignalledColour final {
    ColourMatrix matrix{ColourMatrix::unspecified};
    ColourRange range{ColourRange::unspecified};
    ChromaSiting siting{ChromaSiting::unspecified};
    ColourTransfer transfer{ColourTransfer::unspecified};
    ColourPrimaries primaries{ColourPrimaries::unspecified};

    [[nodiscard]] friend bool operator==(const SignalledColour&, const SignalledColour&) = default;
};

// What the importer is told. Defaults are recorded so telemetry can show
// that "unspecified" was resolved by §3's rule, not signalled.
struct ResolvedColour final {
    ColourMatrix matrix{ColourMatrix::bt709};
    ColourRange range{ColourRange::limited};
    ChromaSiting siting{ChromaSiting::left};
    bool matrix_defaulted{};
    bool range_defaulted{};
    bool siting_defaulted{};

    [[nodiscard]] friend bool operator==(const ResolvedColour&, const ResolvedColour&) = default;
};

struct ColourResolution final {
    std::optional<ResolvedColour> colour{};
    std::optional<Refusal> refusal{}; // colour_unsupported with the field as cause
};

// §3 "Colour": unspecified matrix is BT.709 at 720 visible lines and above,
// BT.601 below; unspecified range is limited; v1 is SDR, so PQ, HLG, BT.2020
// and any other value the path cannot express are refused.
[[nodiscard]] ColourResolution resolve_colour(const SignalledColour& signalled, std::uint32_t visible_height);

struct Rect final {
    std::uint32_t x{};
    std::uint32_t y{};
    std::uint32_t width{};
    std::uint32_t height{};

    [[nodiscard]] friend bool operator==(const Rect&, const Rect&) = default;
};

// Plane fds are borrowed from the pool (§4 "fds"): valid until the lease's
// retirement completes; the consumer never closes them. Import caches key on
// allocation_id, never on the fd number (§8).
struct PlaneDescriptor final {
    int fd{-1};
    std::uint64_t allocation_id{};
    std::uint64_t offset{};
    std::uint32_t pitch{};

    [[nodiscard]] friend bool operator==(const PlaneDescriptor&, const PlaneDescriptor&) = default;
};

struct AllocationInfo final {
    std::uint64_t allocation_id{};
    std::uint64_t size{};
};

// §8 identities plus the AU's correlation metadata (§11).
struct FrameIdentity final {
    std::uint64_t stream_id{};
    std::uint64_t capture_generation{};
    std::uint32_t buffer_index{};
    std::uint64_t frame{};
    std::uint64_t sequence{};
    std::uint64_t timestamp_ns{};

    [[nodiscard]] friend bool operator==(const FrameIdentity&, const FrameIdentity&) = default;
};

// The public descriptor (§3). It carries no NVIDIA, GStreamer, EGL or Qt
// type: the presentation library maps it onto EGL_EXT_image_dma_buf_import.
struct GpuFrame final {
    std::uint32_t coded_width{};
    std::uint32_t coded_height{};
    Rect visible{};
    std::uint32_t fourcc{};
    std::uint8_t bit_depth{};
    std::uint8_t plane_count{};
    std::array<PlaneDescriptor, 2> planes{};
    std::uint64_t modifier{kModifierInvalid};
    LayoutSource layout_source{LayoutSource::qualified};
    ResolvedColour colour{};
    FrameIdentity identity{};
};

// Bounds and format checks of §3. Offsets, pitches and plane extents are
// checked against the allocation sizes with overflow-safe arithmetic; a
// non-zero crop origin is crop_unsupported; everything else that fails is
// invalid_descriptor with the failed check as cause.
[[nodiscard]] std::optional<Refusal> validate_descriptor(const GpuFrame& frame,
                                                         std::span<const AllocationInfo> allocations);

// §3: "the descriptor must stay identical for every frame of that
// allocation". Compares layout fields only (geometry, format, planes,
// modifier, source, colour), not the per-frame identity.
[[nodiscard]] bool same_layout(const GpuFrame& a, const GpuFrame& b) noexcept;

} // namespace aa::consumer::gpu
