// SPDX-License-Identifier: GPL-3.0-or-later
#include "KnownPatchPixels.hpp"

#include <aa/consumer/gpu/KnownFrame.hpp>

#include <gtest/gtest.h>

namespace aa::consumer::gpu {
namespace {

using protocol::VideoCodec;

TEST(KnownFrame, ClassesCoverH264AndH265AtTheProposedSizes) {
    for (const auto codec : {VideoCodec::h264, VideoCodec::h265}) {
        for (const auto& [width, height] : {std::pair{800U, 480U}, {1280U, 720U}, {1920U, 1080U}, {2560U, 1440U}}) {
            EXPECT_NE(find_known_idr(codec, 8, width, height), nullptr);
            EXPECT_EQ(find_known_idr(codec, 10, width, height), nullptr);
        }
        EXPECT_EQ(find_known_idr(codec, 8, 640, 480), nullptr);
    }
}

TEST(KnownFrame, PatchesAreInsideTheSmallestPictureAndDoNotOverlap) {
    for (const auto& [width, height] : {std::pair{800U, 480U}, {1920U, 1080U}}) {
        const auto patches = known_patches(width, height);
        for (std::size_t i = 0; i < patches.size(); ++i) {
            const Rect& a = patches[i];
            EXPECT_LE(a.x + a.width, width);
            EXPECT_LE(a.y + a.height, height);
            EXPECT_EQ(a.x % kKnownCell, 0U);
            EXPECT_EQ(a.y % kKnownCell, 0U);
            for (std::size_t j = i + 1; j < patches.size(); ++j) {
                const Rect& b = patches[j];
                EXPECT_TRUE(a.x + a.width <= b.x || b.x + b.width <= a.x || a.y + a.height <= b.y
                            || b.y + b.height <= a.y);
            }
        }
    }
}

// The generator (tools/gpu-known-idr/generate.py) uses the same pattern; these
// values pin both sides.
TEST(KnownFrame, PatternGoldenValues) {
    const KnownYuv first = known_cell(0, 0, 0);
    const KnownYuv other = known_cell(4, 11, 7);
    EXPECT_EQ(first.y, test::kGolden000[0]);
    EXPECT_EQ(first.u, test::kGolden000[1]);
    EXPECT_EQ(first.v, test::kGolden000[2]);
    EXPECT_EQ(other.y, test::kGolden4117[0]);
    EXPECT_EQ(other.u, test::kGolden4117[1]);
    EXPECT_EQ(other.v, test::kGolden4117[2]);
}

TEST(KnownFrame, ExactPixelsPass) {
    PatternResult result;
    for (std::size_t patch = 0; patch < kKnownPatches; ++patch) {
        compare_known_patch(patch, test::known_patch_rgba(patch), result);
    }
    EXPECT_TRUE(result.pass()) << result.mismatched;
    EXPECT_EQ(result.compared, kKnownPatches * kKnownPatchCells * kKnownPatchCells * 64);
}

TEST(KnownFrame, FlippedShiftedOrSwappedPixelsFail) {
    const auto exact = test::known_patch_rgba(0);
    auto flipped = exact;
    for (std::uint32_t row = 0; row < kKnownPatch; ++row) {
        std::copy_n(exact.begin() + (kKnownPatch - 1 - row) * kKnownPatch * 4, kKnownPatch * 4,
                    flipped.begin() + row * kKnownPatch * 4);
    }
    // A block-linear mistake moves whole GOBs: 8 rows.
    auto shifted = exact;
    std::rotate(shifted.begin(), shifted.begin() + 8 * kKnownPatch * 4, shifted.end());
    auto swapped = exact;
    for (std::size_t at = 0; at < swapped.size(); at += 4) {
        std::swap(swapped[at], swapped[at + 2]);
    }
    for (const auto& pixels : {flipped, shifted, swapped, test::known_patch_rgba(1)}) {
        PatternResult result;
        compare_known_patch(0, pixels, result);
        EXPECT_FALSE(result.pass()) << result.mismatched << '/' << result.compared;
    }
}

TEST(KnownFrame, WrongSizeComparesNothing) {
    PatternResult result;
    compare_known_patch(0, std::vector<std::uint8_t>(16), result);
    compare_known_patch(kKnownPatches, test::known_patch_rgba(0), result);
    EXPECT_EQ(result.compared, 0U);
    EXPECT_FALSE(result.pass());
}

} // namespace
} // namespace aa::consumer::gpu
