// SPDX-License-Identifier: GPL-3.0-or-later
#include <aa/consumer/gpu/KnownFrame.hpp>

#include "KnownIdrData.hpp" // generated at build time from known_idr/

#include <algorithm>
#include <cmath>
#include <cstdlib>

namespace aa::consumer::gpu {

std::span<const KnownIdr> known_idrs() noexcept { return known_idr_data::kIdrs; }

const KnownIdr* find_known_idr(protocol::VideoCodec codec, std::uint8_t bit_depth, std::uint32_t width,
                               std::uint32_t height) noexcept {
    for (const KnownIdr& idr : known_idrs()) {
        if (idr.codec == codec && idr.bit_depth == bit_depth && idr.width == width && idr.height == height) {
            return &idr;
        }
    }
    return nullptr;
}

std::array<Rect, kKnownPatches> known_patches(std::uint32_t width, std::uint32_t height) noexcept {
    const auto align = [](std::uint32_t value) { return value / kKnownCell * kKnownCell; };
    const std::uint32_t right = width > kKnownPatch ? align(width - kKnownPatch) : 0;
    const std::uint32_t bottom = height > kKnownPatch ? align(height - kKnownPatch) : 0;
    const auto patch = [](std::uint32_t x, std::uint32_t y) { return Rect{x, y, kKnownPatch, kKnownPatch}; };
    return {patch(0, 0), patch(right, 0), patch(0, bottom), patch(right, bottom),
            patch(align(right / 2), align(bottom / 2))};
}

KnownYuv known_cell(std::uint32_t patch, std::uint32_t column, std::uint32_t row) noexcept {
    const auto value = [&](std::uint32_t channel) {
        std::uint32_t hash = 0x811c9dc5U;
        for (const std::uint32_t part : {patch, column, row, channel}) {
            hash ^= part + 1U;
            hash *= 0x01000193U;
        }
        hash ^= hash >> 13U;
        hash *= 0x5bd1e995U;
        hash ^= hash >> 15U;
        return hash;
    };
    return KnownYuv{static_cast<std::uint8_t>(48 + value(0) % 153), static_cast<std::uint8_t>(96 + value(1) % 65),
                    static_cast<std::uint8_t>(96 + value(2) % 65)};
}

namespace {
std::array<int, 3> bt709_limited(const KnownYuv& yuv) {
    constexpr double kr = 0.2126;
    constexpr double kb = 0.0722;
    constexpr double kg = 1.0 - kr - kb;
    const double y = (yuv.y - 16) / 219.0;
    const double pb = (yuv.u - 128) / 224.0;
    const double pr = (yuv.v - 128) / 224.0;
    const double r = y + 2.0 * (1.0 - kr) * pr;
    const double b = y + 2.0 * (1.0 - kb) * pb;
    const double g = (y - kr * r - kb * b) / kg;
    const auto level = [](double channel) {
        return static_cast<int>(std::lround(std::clamp(channel, 0.0, 1.0) * 255.0));
    };
    return {level(r), level(g), level(b)};
}
} // namespace

void compare_known_patch(std::size_t patch, std::span<const std::uint8_t> rgba, PatternResult& result) noexcept {
    if (patch >= kKnownPatches || rgba.size() != std::size_t{kKnownPatch} * kKnownPatch * 4) {
        return;
    }
    constexpr std::uint32_t inset = kKnownCell / 4;
    for (std::uint32_t row = 0; row < kKnownPatchCells; ++row) {
        for (std::uint32_t column = 0; column < kKnownPatchCells; ++column) {
            const auto expected = bt709_limited(known_cell(static_cast<std::uint32_t>(patch), column, row));
            for (std::uint32_t y = row * kKnownCell + inset; y < (row + 1) * kKnownCell - inset; ++y) {
                for (std::uint32_t x = column * kKnownCell + inset; x < (column + 1) * kKnownCell - inset; ++x) {
                    const std::size_t at = (std::size_t{y} * kKnownPatch + x) * 4;
                    std::uint32_t error = 0;
                    for (std::size_t channel = 0; channel < 3; ++channel) {
                        error = std::max(error, static_cast<std::uint32_t>(
                                                    std::abs(int{rgba[at + channel]} - expected[channel])));
                    }
                    ++result.compared;
                    result.mismatched += error > kKnownTolerance ? 1U : 0U;
                    result.max_error = std::max(result.max_error, error);
                }
            }
        }
    }
}

} // namespace aa::consumer::gpu
