// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/consumer/UploadFrame.hpp>
#include <array>

namespace aa::display::quick_video {

struct UploadColourTransform final {
    std::array<float, 3> offset;
    std::array<float, 3> red;
    std::array<float, 3> green;
    std::array<float, 3> blue;
};

constexpr UploadColourTransform upload_transform(consumer::YuvMatrix matrix,
                                                  consumer::YuvRange range, int height) {
    const bool bt709 = matrix == consumer::YuvMatrix::bt709 ||
        (matrix == consumer::YuvMatrix::unspecified && height >= 720);
    const bool full = range == consumer::YuvRange::full;
    const float kr = bt709 ? 0.2126F : 0.299F;
    const float kb = bt709 ? 0.0722F : 0.114F;
    const float kg = 1.0F - kr - kb;
    const float luma = full ? 1.0F : 255.0F / 219.0F;
    const float chroma = full ? 1.0F : 255.0F / 224.0F;
    return {
        {full ? 0.0F : 16.0F / 255.0F, 128.0F / 255.0F, 128.0F / 255.0F},
        {luma, 0.0F, 2.0F * (1.0F - kr) * chroma},
        {luma, -2.0F * kb * (1.0F - kb) * chroma / kg, -2.0F * kr * (1.0F - kr) * chroma / kg},
        {luma, 2.0F * (1.0F - kb) * chroma, 0.0F}
    };
}

} // namespace aa::display::quick_video
