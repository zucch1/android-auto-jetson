// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/consumer/gpu/FrameDescriptor.hpp>
#include <aa/consumer/gpu/VideoPath.hpp>
#include <aa/protocol/Protocol.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace aa::consumer::gpu {

// §3 rule 3: the platform a layout was qualified on. Any field changing
// refuses every entry recorded on the old value. Collected at run time from
// public sources only (/etc/nv_tegra_release, the package database, uname,
// the device tree, the decoder library the process loaded and the EGL client
// the presentation library opened); see PlatformProbe.hpp.
struct PlatformFingerprint final {
    std::string l4t_release;                                    // "R39.2.2"
    std::vector<std::pair<std::string, std::string>> packages;  // name -> version
    std::string kernel_release;                                 // uname -r
    std::string egl_vendor;
    std::string egl_version;
    // The Jetson module: the first (most specific) /proc/device-tree/compatible
    // entry, e.g. "nvidia,p3768-0000+p3767-0005-super". Empty when unreadable.
    std::string module;
    // The decoder library dlopen resolved (realpath) and its content identity
    // ("fnv1a64:<16 hex>:<bytes>"). Empty when unknown or unreadable.
    std::string decoder_library;
    std::string decoder_library_digest;

    // Stable text form: fields in a fixed order, packages sorted by name. Two
    // fingerprints are the same platform exactly when these strings match.
    [[nodiscard]] std::string canonical() const;
    [[nodiscard]] std::string package_version(std::string_view name) const;
};

// Name of the package whose version keys an entry (§3 rule 2, "NVIDIA
// multimedia package versions").
inline constexpr std::string_view kMultimediaPackage = "nvidia-l4t-multimedia";

// The routes §15 names. Only route A is built; the enum keeps the key explicit.
enum class DecoderRoute : std::uint8_t { v4l2 };

enum class EntryStatus : std::uint8_t {
    provisional, // evidence collected, NOT owner-approved: production refuses it
    approved,    // owner-approved (§3 rule 2)
};

// One allowlist entry. Key: L4T release, multimedia package version, route,
// codec, bit depth and coded-size class (inclusive). It fixes the full
// modifier and how pitch, plane offset and allocation size are derived; the
// V4L2 `bytesperline` is never trusted (§3 "Pitch").
struct LayoutEntry final {
    std::string l4t_release;
    std::string multimedia_version;
    DecoderRoute route{DecoderRoute::v4l2};
    protocol::VideoCodec codec{protocol::VideoCodec::h264};
    std::uint8_t bit_depth{8};
    std::uint32_t min_coded_width{};
    std::uint32_t max_coded_width{};
    std::uint32_t min_coded_height{};
    std::uint32_t max_coded_height{};
    std::string fingerprint; // PlatformFingerprint::canonical() of the evidence run

    std::uint32_t fourcc{kFourccNv12};
    std::uint64_t modifier{kModifierInvalid};
    std::uint8_t plane_count{2};  // planes the capture queue reports
    std::uint8_t distinct_fds{1}; // distinct allocations per buffer (V4L2: one, E3)
    std::uint32_t pitch_alignment{};      // pitch = align(coded_width * bytes/sample, this)
    std::uint32_t plane1_row_alignment{}; // plane-1 offset = pitch * align(coded_height, this)
    std::uint32_t chroma_row_alignment{}; // chroma extent = pitch * align(coded_height / 2, this)
    std::uint64_t allocation_alignment{1};
    bool allocation_size_exact{};         // size == align(chroma end, allocation_alignment)
    // Explicit offsets, for a size whose measured offsets no alignment gives
    // (800x480, #85 evidence). Both set or both 0; only for a class of one
    // coded size. They replace the row and allocation alignments.
    std::uint64_t fixed_plane1_offset{};
    std::uint64_t fixed_allocation_size{};
    std::uint32_t progress_reserve{};     // buffers the decoder needs to make progress (§6)

    EntryStatus status{EntryStatus::provisional};
    std::string evidence; // where the owner can read the evidence (issue comment, archive)
};

// The layout one entry derives for one coded size.
struct DerivedLayout final {
    std::uint32_t fourcc{};
    std::uint8_t bit_depth{};
    std::uint64_t modifier{};
    std::uint32_t coded_width{};
    std::uint32_t coded_height{};
    std::uint32_t pitch{};
    std::uint64_t plane1_offset{};
    std::uint64_t min_allocation_size{};
    bool allocation_size_exact{};
    std::uint8_t plane_count{};
    std::uint8_t distinct_fds{};
    std::uint32_t progress_reserve{};
    EntryStatus status{};
    std::string evidence;
};

struct LayoutQuery final {
    PlatformFingerprint platform;
    DecoderRoute route{DecoderRoute::v4l2};
    protocol::VideoCodec codec{protocol::VideoCodec::h264};
    std::uint8_t bit_depth{8};
    std::uint32_t coded_width{};
    std::uint32_t coded_height{};
};

struct LayoutLookup final {
    std::optional<DerivedLayout> layout{};
    std::optional<Refusal> refusal{}; // always layout_unqualified, with a cause
};

// §3 rule 2. Causes, in check order: `unknown_configuration` (no entry for
// route/codec/depth/size), `platform_unlisted` (no entry for this L4T release
// and multimedia version), `ambiguous_entries` (more than one entry matches;
// never guessed), `fingerprint_changed` (also when the module or decoder
// library identity is missing), `entry_not_approved` (provisional),
// `derivation_invalid` (an entry that cannot derive a layout).
class LayoutAllowlist final {
public:
    explicit LayoutAllowlist(std::vector<LayoutEntry> entries);

    // The owner-approved entries compiled into this build: H.264 and H.265,
    // 8 bit, at 800x480, 1280x720, 1920x1088 and 2560x1440, on one exact
    // platform fingerprint (#85, approved 2026-12-04). Any other class or
    // platform is refused `layout_unqualified`. Route A stays opt-in.
    [[nodiscard]] static const LayoutAllowlist& shipped();

    // Production lookup: provisional entries are refused (`entry_not_approved`).
    [[nodiscard]] LayoutLookup find(const LayoutQuery& query) const;
    // Qualification harness ONLY: also derives provisional entries. The
    // derived layout keeps its status through check_pool(), and the
    // production open (QualifiedOpen, OpenAdmission::production) refuses it.
    [[nodiscard]] LayoutLookup find_for_qualification_harness(const LayoutQuery& query) const;
    [[nodiscard]] const std::vector<LayoutEntry>& entries() const noexcept { return entries_; }

private:
    [[nodiscard]] LayoutLookup lookup(const LayoutQuery& query, bool allow_provisional) const;
    std::vector<LayoutEntry> entries_;
};

[[nodiscard]] std::optional<DerivedLayout> derive_layout(const LayoutEntry& entry, std::uint32_t coded_width,
                                                         std::uint32_t coded_height);

// ---- Per-pool check (§3 rule 2, second bullet) ----------------------------

// What the backend observed for one capture plane after REQBUFS/QUERYBUF/
// EXPBUF. `inode` and `allocation_size` come from fstat and lseek on the
// exported fd; `reported_offset` is data_offset + QUERYBUF mem_offset.
struct ObservedPlane final {
    int fd{-1};
    std::uint64_t inode{};
    std::uint64_t allocation_size{};
    std::uint64_t reported_offset{};
    std::uint32_t reported_pitch{}; // recorded, never trusted
};

struct ObservedBuffer final {
    std::uint32_t index{};
    std::vector<ObservedPlane> planes;
};

struct ObservedPool final {
    std::uint32_t fourcc{};
    std::uint32_t coded_width{};
    std::uint32_t coded_height{};
    Rect visible{}; // G_CROP at SOURCE_CHANGE
    std::uint32_t requested{};
    std::vector<ObservedBuffer> buffers; // one per granted buffer
};

// A buffer that passed its pool check: its stable identity and the template
// descriptor every frame of it must match.
struct QualifiedBuffer final {
    std::uint32_t index{};
    std::uint64_t inode{};
    std::uint64_t allocation_size{};
    std::vector<int> distinct_fds; // each closed once by the pool owner (§4)
    GpuFrame layout;               // identity left empty; colour set per frame
};

struct PoolCheck final {
    std::vector<QualifiedBuffer> buffers{};
    EntryStatus status{EntryStatus::provisional}; // carried from the DerivedLayout
    std::optional<Refusal> refusal{}; // layout_unqualified, cause `pool_check:<what>`
};

// Presenter credits per active pool (§6).
inline constexpr std::uint32_t kPresenterCredits = 3;

// One fd names one allocation across the whole pool (pool_check:fd_identity).
// Plane count, distinct allocations, allocation sizes and offsets against the
// derived layout; buffers must not alias one another; the granted count must
// keep the entry's progress reserve plus the presenter credits (§6). Fresh
// allocation IDs are assigned: they are never fd numbers.
[[nodiscard]] PoolCheck check_pool(const DerivedLayout& layout, const ObservedPool& pool);

// Process-wide monotonic identities (§8). Never reused, never zero.
[[nodiscard]] std::uint64_t next_allocation_id() noexcept;
[[nodiscard]] std::uint64_t next_capture_generation() noexcept;
[[nodiscard]] std::uint64_t next_stream_id() noexcept;

// Import caches key on this, never on an fd number (§8).
struct ImportCacheKey final {
    std::uint64_t graphics_generation{};
    std::uint64_t capture_generation{};
    std::uint64_t allocation_id{};

    [[nodiscard]] friend bool operator==(const ImportCacheKey&, const ImportCacheKey&) = default;
};
struct ImportCacheKeyHash final {
    [[nodiscard]] std::size_t operator()(const ImportCacheKey& key) const noexcept;
};

} // namespace aa::consumer::gpu
