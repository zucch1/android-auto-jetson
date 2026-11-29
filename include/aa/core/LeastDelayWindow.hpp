// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>

namespace aa::core {

// The least value noted in the last 4 s, in whole 250 ms buckets. Times are
// nanoseconds since an origin the owner picks. Fixed size; no allocation.
class LeastWindow final {
public:
    static constexpr std::int64_t kWindowNs = 4'000'000'000;

    void clear() noexcept { buckets_.fill({}); }

    void note(std::int64_t at, std::int64_t value) noexcept {
        const auto index = std::max<std::int64_t>(0, at) / kBucketNs;
        auto& bucket = buckets_[static_cast<std::size_t>(index) % kBuckets];
        if (bucket.index != index) { bucket = {index, value}; }
        bucket.least = std::min(bucket.least, value);
    }

    // Of the window ending in `at`'s bucket.
    [[nodiscard]] std::optional<std::int64_t> least(std::int64_t at) const noexcept {
        const auto newest = std::max<std::int64_t>(0, at) / kBucketNs;
        std::optional<std::int64_t> result;
        for (const auto& bucket : buckets_) {
            if (bucket.index < 0 || bucket.index + static_cast<std::int64_t>(kBuckets) <= newest) { continue; }
            result = result ? std::min(*result, bucket.least) : bucket.least;
        }
        return result;
    }

private:
    static constexpr std::size_t kBuckets = 16;
    static constexpr std::int64_t kBucketNs = kWindowNs / static_cast<std::int64_t>(kBuckets);
    struct Bucket final {
        std::int64_t index{-1}; // bucket number since the origin
        std::int64_t least{};
    };
    std::array<Bucket, kBuckets> buckets_{};
};

} // namespace aa::core
