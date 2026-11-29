// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>

namespace aa::wired_receiver {

// #255: maps the phone's per-frame timestamp (microseconds, the phone's clock)
// to a content time on the receiver's monotonic clock: phone time plus the
// lower envelope of arrival - phone time, i.e. when the frame would have
// arrived had the link not delayed it. The envelope is the least offset of the
// last 4 s (the audio playout's own window, PlayoutPolicy::window, whose
// reported content clock is the same kind of envelope), so clock drift and a
// changed path are followed. It moves by a bounded share of the phone time that
// passes, so content times keep the phone's cadence. Content times strictly
// increase and are never after the arrival (but for 1 ns steps when arrivals
// do not advance).
//
// A frame whose timestamp cannot be trusted keeps its arrival time and restarts
// the mapping: the first frame, a missing, repeated or backward timestamp, or
// one that puts the frame implausibly early or late against the envelope (a
// clock jump) or follows a silence longer than the window. Fixed-size state; no
// allocation.
class VideoContentClock final {
public:
    static constexpr std::int64_t kWindowNs = 4'000'000'000;
    static constexpr std::int64_t kMaxEarlyNs = 500'000'000;
    static constexpr std::int64_t kMaxLateNs = 2'000'000'000;
    // Fall: half the phone time that passes (a late first frame is corrected
    // within a few frames, and content still advances at least half as fast).
    // Rise: an eighth.
    static constexpr std::int64_t kFallShare = 2;
    static constexpr std::int64_t kRiseShare = 8;

    struct Stats final {
        std::uint64_t paced{};  // frames stamped with the phone's cadence
        std::uint64_t resets{}; // restarts after the first frame
        std::int64_t lateness_ns{};      // newest frame's arrival - content
        std::int64_t peak_lateness_ns{}; // since the last take_peak()
        std::int64_t drift_ns{};         // envelope since the last restart
    };

    // Arrivals are monotonic-clock nanoseconds; a phone time of 0 is missing.
    [[nodiscard]] std::int64_t map(std::uint64_t phone_us, std::int64_t arrival_ns) noexcept {
        const auto content = phone_us != 0 ? envelope_time(phone_us, arrival_ns) : restart(0, arrival_ns);
        // The decoder needs strictly increasing, unique timestamps.
        auto stamped = std::min(content, arrival_ns);
        if (last_content_ && stamped <= *last_content_) { stamped = *last_content_ + 1; }
        last_content_ = stamped;
        stats_.lateness_ns = std::max<std::int64_t>(0, arrival_ns - stamped);
        stats_.peak_lateness_ns = std::max(stats_.peak_lateness_ns, stats_.lateness_ns);
        return stamped;
    }

    // Forgets the mapping (a new session or stream), not the last content time.
    void reset() noexcept {
        if (last_phone_us_ != 0) { ++stats_.resets; }
        last_phone_us_ = 0;
    }

    [[nodiscard]] const Stats& stats() const noexcept { return stats_; }
    [[nodiscard]] std::int64_t take_peak() noexcept {
        const auto peak = stats_.peak_lateness_ns;
        stats_.peak_lateness_ns = stats_.lateness_ns;
        return peak;
    }

private:
    static constexpr std::size_t kBuckets = 16;
    static constexpr std::int64_t kBucketNs = kWindowNs / static_cast<std::int64_t>(kBuckets);
    struct Bucket final {
        std::int64_t index{-1}; // bucket number since the restart
        std::int64_t least{};   // least offset in it
    };

    [[nodiscard]] std::int64_t restart(std::uint64_t phone_us, std::int64_t arrival_ns) noexcept {
        reset();
        last_phone_us_ = phone_us;
        origin_ns_ = arrival_ns;
        phone_ns_ = 0;
        envelope_ns_ = 0;
        stats_.drift_ns = 0;
        buckets_.fill({});
        note(0, 0);
        return arrival_ns;
    }

    void note(std::int64_t since_origin, std::int64_t offset) noexcept {
        const auto index = std::max<std::int64_t>(0, since_origin) / kBucketNs;
        auto& bucket = buckets_[static_cast<std::size_t>(index) % kBuckets];
        if (bucket.index != index) { bucket = {index, offset}; }
        bucket.least = std::min(bucket.least, offset);
    }

    // The least offset of the window ending in `since_origin`'s bucket.
    [[nodiscard]] std::optional<std::int64_t> least(std::int64_t since_origin) const noexcept {
        const auto newest = std::max<std::int64_t>(0, since_origin) / kBucketNs;
        std::optional<std::int64_t> result;
        for (const auto& bucket : buckets_) {
            if (bucket.index < 0 || bucket.index + static_cast<std::int64_t>(kBuckets) <= newest) { continue; }
            result = result ? std::min(*result, bucket.least) : bucket.least;
        }
        return result;
    }

    [[nodiscard]] std::int64_t envelope_time(std::uint64_t phone_us, std::int64_t arrival_ns) noexcept {
        if (last_phone_us_ == 0) { return restart(phone_us, arrival_ns); }
        // Modular difference: a counter that wraps at 2^64 keeps advancing.
        const auto delta_us = static_cast<std::int64_t>(phone_us - last_phone_us_);
        constexpr std::int64_t kMaxDeltaUs = 60'000'000;
        if (delta_us <= 0 || delta_us > kMaxDeltaUs) { return restart(phone_us, arrival_ns); }
        const auto delta_ns = delta_us * 1'000;
        const auto since_origin = arrival_ns - origin_ns_;
        const auto offset = since_origin - (phone_ns_ + delta_ns);
        if (offset < envelope_ns_ - kMaxEarlyNs || offset > envelope_ns_ + kMaxLateNs || !least(since_origin)) {
            return restart(phone_us, arrival_ns);
        }
        last_phone_us_ = phone_us;
        phone_ns_ += delta_ns;
        note(since_origin, offset);
        envelope_ns_ += std::clamp(*least(since_origin) - envelope_ns_, -delta_ns / kFallShare,
                                   delta_ns / kRiseShare);
        stats_.drift_ns = envelope_ns_;
        ++stats_.paced;
        return origin_ns_ + phone_ns_ + envelope_ns_;
    }

    std::uint64_t last_phone_us_{};
    std::optional<std::int64_t> last_content_;
    std::int64_t origin_ns_{};   // arrival of the frame the mapping started at
    std::int64_t phone_ns_{};    // phone time since that frame
    std::int64_t envelope_ns_{}; // content = origin + phone time + envelope
    std::array<Bucket, kBuckets> buckets_{};
    Stats stats_{};
};

} // namespace aa::wired_receiver
