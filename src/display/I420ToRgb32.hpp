// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>

namespace aa::display {

// Tightly packed I420 of even width and height to 0xffRRGGBB, full-range BT.601 approximation: the CPU
// raster path's conversion. It runs on the GUI thread, which also reads the
// next picture, so its time is added to the delay twice (#493). The 16-pixel
// blocks of 8- and 16-bit values are there for the compiler to vectorise.
inline void i420_to_rgb32(const std::uint8_t* y_plane, const std::uint8_t* u_plane, const std::uint8_t* v_plane,
                          std::size_t width, std::size_t height, std::uint32_t* pixels,
                          std::size_t pixels_per_line) noexcept {
    constexpr std::size_t kBlock = 16;
    using Lane = std::array<std::int16_t, kBlock>;
    using Bytes = std::array<std::uint8_t, kBlock>;
    const auto add = [](const std::uint8_t* y, const Lane& chroma) {
        Bytes sum;
        for (std::size_t i = 0; i < kBlock; ++i) {
            const auto value = static_cast<std::int16_t>(y[i] + chroma[i]);
            sum[i] = static_cast<std::uint8_t>(std::clamp<std::int16_t>(value, 0, 255));
        }
        return sum;
    };
    const auto convert = [add](const std::uint8_t* y, const std::uint8_t* u, const std::uint8_t* v,
                               std::uint32_t* out) {
        // (359 * cr) >> 8, (88 * cb + 183 * cr) >> 8 and (454 * cb) >> 8, with
        // whole multiples of 256 taken out so that no product leaves 16 bits.
        Lane cb;
        Lane cr;
        for (std::size_t i = 0; i < kBlock / 2; ++i) {
            cb[2 * i] = cb[2 * i + 1] = static_cast<std::int16_t>(u[i] - 128);
            cr[2 * i] = cr[2 * i + 1] = static_cast<std::int16_t>(v[i] - 128);
        }
        Lane red;
        Lane green;
        Lane blue;
        for (std::size_t i = 0; i < kBlock; ++i) {
            red[i] = static_cast<std::int16_t>(cr[i] + (static_cast<std::int16_t>(103 * cr[i]) >> 8));
            green[i] = static_cast<std::int16_t>(
                -cr[i] - (static_cast<std::int16_t>(88 * cb[i] - 73 * cr[i]) >> 8));
            blue[i] = static_cast<std::int16_t>(cb[i] + (static_cast<std::int16_t>(198 * cb[i]) >> 8));
        }
        const Bytes r = add(y, red);
        const Bytes g = add(y, green);
        const Bytes b = add(y, blue);
        for (std::size_t i = 0; i < kBlock; ++i) {
            out[i] = 0xff000000U | (std::uint32_t{r[i]} << 16U) | (std::uint32_t{g[i]} << 8U) | b[i];
        }
    };
    const std::size_t blocks_end = width - width % kBlock;
    for (std::size_t row = 0; row < height; ++row) {
        const std::uint8_t* y = y_plane + row * width;
        const std::uint8_t* u = u_plane + (row / 2) * (width / 2);
        const std::uint8_t* v = v_plane + (row / 2) * (width / 2);
        std::uint32_t* line = pixels + row * pixels_per_line;
        for (std::size_t x = 0; x < blocks_end; x += kBlock) {
            convert(y + x, u + x / 2, v + x / 2, line + x);
        }
        if (const std::size_t rest = width - blocks_end; rest != 0) {
            std::array<std::uint8_t, kBlock> last_y{};
            std::array<std::uint8_t, kBlock / 2> last_u{};
            std::array<std::uint8_t, kBlock / 2> last_v{};
            std::array<std::uint32_t, kBlock> last{};
            std::copy_n(y + blocks_end, rest, last_y.begin());
            std::copy_n(u + blocks_end / 2, rest / 2, last_u.begin());
            std::copy_n(v + blocks_end / 2, rest / 2, last_v.begin());
            convert(last_y.data(), last_u.data(), last_v.data(), last.data());
            std::copy_n(last.begin(), rest, line + blocks_end);
        }
    }
}

} // namespace aa::display
