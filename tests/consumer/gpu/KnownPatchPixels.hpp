// SPDX-License-Identifier: GPL-3.0-or-later
// What a correct import of a known patch samples: the pattern as BT.709
// limited-range RGB, computed independently of KnownFrame.cpp.
#pragma once

#include <aa/consumer/gpu/KnownFrame.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <vector>

namespace aa::consumer::gpu::test {

// tools/gpu-known-idr/generate.py cell(0,0,0) and cell(4,11,7).
inline constexpr std::array<int, 3> kGolden000{126, 105, 128};
inline constexpr std::array<int, 3> kGolden4117{81, 135, 130};

inline std::vector<std::uint8_t> known_patch_rgba(std::size_t patch) {
    std::vector<std::uint8_t> rgba(std::size_t{kKnownPatch} * kKnownPatch * 4, 255);
    const auto level = [](double value) {
        return static_cast<std::uint8_t>(std::lround(std::clamp(value, 0.0, 255.0)));
    };
    for (std::uint32_t y = 0; y < kKnownPatch; ++y) {
        for (std::uint32_t x = 0; x < kKnownPatch; ++x) {
            const KnownYuv yuv =
                known_cell(static_cast<std::uint32_t>(patch), x / kKnownCell, y / kKnownCell);
            const double luma = (yuv.y - 16) * 255.0 / 219.0;
            const double cb = (yuv.u - 128) * 255.0 / 224.0;
            const double cr = (yuv.v - 128) * 255.0 / 224.0;
            const std::size_t at = (std::size_t{y} * kKnownPatch + x) * 4;
            rgba[at] = level(luma + 1.5748 * cr);
            rgba[at + 1] = level(luma - 0.1873 * cb - 0.4681 * cr);
            rgba[at + 2] = level(luma + 1.8556 * cb);
        }
    }
    return rgba;
}

} // namespace aa::consumer::gpu::test
