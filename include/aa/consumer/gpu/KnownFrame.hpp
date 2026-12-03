// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/consumer/gpu/FrameDescriptor.hpp>
#include <aa/consumer/gpu/FrameLease.hpp>
#include <aa/protocol/Protocol.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>

namespace aa::consumer::gpu {

// The built-in known IDRs of §8 "Opening a qualified-layout handle", one per
// class: codec, bit depth and visible size. Each is a single self-configuring
// IDR access unit of a fixed asymmetric pattern, BT.709 limited range in its
// VUI, encoded by tools/gpu-known-idr/generate.py (software x264/x265). A held
// AU of a class without one is refused `layout_unqualified` (cause
// `known_idr_unavailable`). A held AU whose parameter sets need another pool
// makes the decoder raise SOURCE_CHANGE, which refuses the handle
// (`pool_replaced`).
struct KnownIdr final {
    protocol::VideoCodec codec{protocol::VideoCodec::h264};
    std::uint8_t bit_depth{8};
    std::uint32_t width{};  // visible
    std::uint32_t height{}; // visible
    std::span<const std::uint8_t> access_unit{};
};

[[nodiscard]] std::span<const KnownIdr> known_idrs() noexcept;
[[nodiscard]] const KnownIdr* find_known_idr(protocol::VideoCodec codec, std::uint8_t bit_depth, std::uint32_t width,
                                             std::uint32_t height) noexcept;

// ---- The pattern ----------------------------------------------------------
// Five detail patches (the four corners and the centre) of pseudo-random flat
// cells, so a wrong block-linear layout, a flip or a swapped plane shows. The
// rest of the picture is flat grey. The generator uses the same function.

inline constexpr std::uint32_t kKnownCell = 16;
inline constexpr std::uint32_t kKnownPatchCells = 12;
inline constexpr std::uint32_t kKnownPatch = kKnownCell * kKnownPatchCells; // 192 luma pixels
inline constexpr std::size_t kKnownPatches = 5;

// Patch rectangles in the visible picture, all aligned to a cell.
[[nodiscard]] std::array<Rect, kKnownPatches> known_patches(std::uint32_t width, std::uint32_t height) noexcept;

struct KnownYuv final {
    std::uint8_t y{};
    std::uint8_t u{};
    std::uint8_t v{};
};
[[nodiscard]] KnownYuv known_cell(std::uint32_t patch, std::uint32_t column, std::uint32_t row) noexcept;

// Comparison of what the real import path sampled. Only the interior 8x8 of a
// cell is compared (chroma upsampling and coding noise stay out of it), against
// BT.709 limited-range RGB.
struct PatternResult final {
    std::uint32_t compared{};
    std::uint32_t mismatched{}; // any channel off by more than the tolerance
    std::uint32_t max_error{};
    // At least 99.5% of the compared pixels within the tolerance.
    [[nodiscard]] bool pass() const noexcept { return compared != 0 && mismatched * 200 <= compared; }
};
inline constexpr std::uint32_t kKnownTolerance = 8;

// `rgba`: exactly kKnownPatch x kKnownPatch RGBA8 pixels of patch `patch`,
// rows top to bottom. A wrong size compares nothing and so fails.
void compare_known_patch(std::size_t patch, std::span<const std::uint8_t> rgba, PatternResult& result) noexcept;

// ---- The real import path -------------------------------------------------

struct KnownFrameVerdict final {
    bool imported{};
    PatternResult pixels{};
    // Taken after glFinish on the checker's context: the known frame's
    // retirement (§8 step 3).
    ContextFinishWitness witness{};
    // Whether the allocation was ever handed to EGL or GL. Left true unless
    // the checker knows it was not: touched without a valid witness
    // quarantines the handle and its exports.
    bool gpu_touched{true};
    std::string detail{};
};

// Samples the decoder's known picture through the same EGL import and external
// sampler the presenter uses (implemented by the presentation library; the
// consumer library includes no EGL header). Called on the decode owner thread,
// under the backend call watchdog.
class KnownFrameChecker {
public:
    KnownFrameChecker() = default;
    KnownFrameChecker(const KnownFrameChecker&) = delete;
    KnownFrameChecker& operator=(const KnownFrameChecker&) = delete;
    virtual ~KnownFrameChecker() = default;
    // `frame.visible` locates the patches. Must finish all GPU use of the
    // buffer and destroy its import before returning.
    [[nodiscard]] virtual KnownFrameVerdict check(const GpuFrame& frame) = 0;
    // Releases anything bound to the calling thread, before it exits.
    virtual void release_thread() noexcept {}
};

} // namespace aa::consumer::gpu
