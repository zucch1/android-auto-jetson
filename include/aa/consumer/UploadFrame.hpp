// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace aa::consumer {

enum class YuvMatrix { unspecified, bt601, bt709 };
enum class YuvRange { unspecified, limited, full };

struct UploadPlane final {
    std::size_t offset{};
    std::size_t stride{};
};

// System-memory I420 owned by the consumer. The graphics adapter receives
// immutable storage, including the positive byte stride of each plane.
// `matrix` and `range` describe the delivered `bytes` after any backend
// conversion (for example, `nvvidconv` on Jetson converts streams with a
// signalled matrix or full range to limited-range BT.601, while streams with
// no matrix and non-full range pass through unchanged). `unspecified` means
// the pixels passed through without a signalled value and the consumer should
// apply its own default/resolution fallback.
struct UploadFrame final {
    std::array<UploadPlane, 3> planes{};
    std::vector<std::uint8_t> bytes{};
    YuvMatrix matrix{};
    YuvRange range{};
    bool chroma_cosited_x{};
    bool chroma_cosited_y{};
    std::uint64_t cpu_copies{};
    std::uint64_t cpu_copied_bytes{};
    std::uint64_t stream_id{};
    std::uint64_t submitted_ns{};
    std::uint64_t decoded_ns{};
};

} // namespace aa::consumer
