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

// One role's least (arrival - phone time) of the last 4 s (#255). The value
// is on an arbitrary modular origin, the same for every role of one phone: only
// the difference of two roles means anything. Not synchronized.
class RoleDelayWindow final {
public:
    void clear() noexcept { started_ = false; }

    // A phone time of 0 is missing.
    void note(std::uint64_t phone_us, std::int64_t arrival_ns) noexcept {
        if (phone_us == 0) { return; }
        const auto delay = static_cast<std::uint64_t>(arrival_ns) - phone_us * 1'000;
        const auto since = arrival_ns - first_ns_;
        const auto value = static_cast<std::int64_t>(delay - reference_);
        const auto current = started_ ? window_.least(since) : std::nullopt;
        // After a silence, or a step of either clock, the old values say nothing.
        constexpr std::int64_t kStepNs = 2'000'000'000;
        if (!current || value > *current + kStepNs || value < *current - kStepNs) {
            started_ = true;
            first_ns_ = arrival_ns;
            reference_ = delay;
            window_.clear();
            window_.note(0, 0);
            return;
        }
        window_.note(since, value);
    }

    // Absent until a whole window has been observed, and after a silent one.
    [[nodiscard]] std::optional<std::uint64_t> least(std::int64_t now_ns) const noexcept {
        if (!started_ || now_ns - first_ns_ < LeastWindow::kWindowNs) { return {}; }
        const auto value = window_.least(now_ns - first_ns_);
        if (!value) { return {}; }
        return reference_ + static_cast<std::uint64_t>(*value);
    }

private:
    bool started_{};
    std::int64_t first_ns_{};
    std::uint64_t reference_{};
    LeastWindow window_{};
};

} // namespace aa::core
