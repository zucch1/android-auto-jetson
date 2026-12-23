// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/core/LeastDelayWindow.hpp>

#include <algorithm>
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
// passes, so content times keep the phone's cadence, and strictly increase.
//
// The mapping restarts at the frame's own arrival (or just after the content
// time before it) on: the first frame, a missing, repeated or backward
// timestamp, one implausibly late, a forward step of the phone's clock, or a
// silence longer than the window. The frame it restarts at may itself be late
// (the oldest of a burst), and then the next ones are placed after their
// arrivals: up to max_lead, at three quarters of the phone's cadence or less,
// until the envelope is reached. So a burst keeps a cadence instead of leaving
// in one instant, and the extra delay is gone about a second later. The
// outlet may explicitly preserve a corroborated pre-stall mapping. Fixed-size
// state; no allocation.
class VideoContentClock final {
public:
    // A phone clock step: a frame this much earlier than any of the window. A
    // link that catches up cannot do it, it only gains a frame's spacing a frame.
    static constexpr std::int64_t kMaxEarlyNs = 100'000'000;
    static constexpr std::int64_t kMaxLateNs = 2'000'000'000;
    static constexpr std::int64_t kMaxLeadNs = 250'000'000;
    // Rise: an eighth of the phone time that passes. Fall: a quarter, and up to
    // all of it as the lead nears its bound.
    static constexpr std::int64_t kRiseShare = 8;
    static constexpr std::int64_t kFallShare = 4;

    struct Stats final {
        std::uint64_t paced{};  // frames stamped with the phone's cadence
        std::uint64_t resets{}; // restarts after the first frame
        std::int64_t lateness_ns{};      // newest frame's arrival - content
        std::int64_t peak_lateness_ns{}; // since the last take_peak()
        std::int64_t drift_ns{};         // envelope since the last restart
    };

    enum class Continuity { steady, suspect, phase_change };

    // Arrivals are monotonic-clock nanoseconds; a phone time of 0 is missing.
    // The content time is at most max_lead_ns after the arrival (but for 1 ns
    // steps that keep the order). Offset telemetry opts into the sub-2 s
    // continuity check before using stamps from this mapping.
    [[nodiscard]] std::int64_t map(std::uint64_t phone_us, std::int64_t arrival_ns,
                                   std::int64_t max_lead_ns = kMaxLeadNs,
                                   bool watch_steps = false, bool retain_mapping = false) noexcept {
        max_lead_ns = std::clamp<std::int64_t>(max_lead_ns, 0, kMaxLeadNs);
        continuity_ = Continuity::steady;
        auto stamped = phone_us != 0
            ? envelope_time(phone_us, arrival_ns, max_lead_ns, watch_steps, retain_mapping)
            : restart(0, arrival_ns);
        last_arrival_ns_ = arrival_ns;
        // The decoder needs strictly increasing, unique timestamps.
        if (last_content_ && stamped <= *last_content_) { stamped = *last_content_ + 1; }
        last_content_ = stamped;
        stats_.lateness_ns = std::max<std::int64_t>(0, arrival_ns - stamped);
        stats_.peak_lateness_ns = std::max(stats_.peak_lateness_ns, stats_.lateness_ns);
        return stamped;
    }

    struct Projection final {
        std::int64_t content_ns;
        std::int64_t step_us;
    };

    // The last accepted mapping, independent of the least-delay window's age.
    [[nodiscard]] std::optional<Projection> project(std::uint64_t phone_us) const noexcept {
        const auto delta = static_cast<std::int64_t>(phone_us - last_phone_us_);
        if (last_phone_us_ == 0 || phone_us == 0 || delta <= 0 || delta > kMaxDeltaUs) { return {}; }
        return Projection{origin_ns_ + phone_ns_ + delta * 1'000 + envelope_ns_, delta};
    }

    // A projection can outlive the least-delay samples used by normal pacing.
    [[nodiscard]] bool would_reanchor_late(std::int64_t arrival_ns, std::int64_t lag_ns) const noexcept {
        return lag_ns > kMaxLateNs || !window_.least(arrival_ns - origin_ns_);
    }

    // Forgets the mapping (a new session or stream), not the last content time.
    void reset() noexcept {
        if (last_phone_us_ != 0) { ++stats_.resets; }
        last_phone_us_ = 0;
        candidate_.reset();
        continuity_ = Continuity::steady;
    }

    [[nodiscard]] const Stats& stats() const noexcept { return stats_; }
    [[nodiscard]] Continuity continuity() const noexcept { return continuity_; }
    [[nodiscard]] std::int64_t take_peak() noexcept {
        const auto peak = stats_.peak_lateness_ns;
        stats_.peak_lateness_ns = stats_.lateness_ns;
        return peak;
    }

private:
    static constexpr std::int64_t kMaxDeltaUs = 60'000'000;
    // A phase change must survive several arrivals. Keep the old lower envelope
    // while testing it. A late residual without a phone gap can be a queue
    // building up or a longer path: phone cadence varies by tens of ms over
    // Wi-Fi (25-66 ms in the A26 capture), so only a gap past kLatePhoneGapNs
    // counts as one. A backward step smaller than the arrival gap it lands in
    // looks like a stall and is only caught above kAmbiguousGapNs.
    static constexpr std::int64_t kPhaseToleranceNs = 50'000'000;
    static constexpr std::int64_t kAmbiguousGapNs = 200'000'000;
    static constexpr std::int64_t kLatePhoneGapNs = 100'000'000;
    struct Candidate final {
        std::int64_t offset;
        std::int64_t limit; // suspect side of the old envelope
        unsigned samples{1};
    };

    [[nodiscard]] Continuity observe_phase(std::int64_t offset, std::int64_t least,
                                           std::int64_t delta_ns, std::int64_t arrival_delta_ns) noexcept {
        if (candidate_) {
            auto& c = *candidate_;
            const bool early = c.offset < c.limit;
            if ((early && offset >= c.limit) || (!early && offset <= c.limit)) {
                candidate_.reset();
            } else {
                // At 60 fps three pictures from a queued burst fit inside
                // 50 ms. While phone time gains on ingress they do not
                // corroborate a new phase. Keep the mapping suspect until
                // the burst clears or ordinary cadence confirms the step.
                const bool catching_up = !early && arrival_delta_ns <= delta_ns / 2;
                if (offset < c.offset - kPhaseToleranceNs ||
                    offset > c.offset + kPhaseToleranceNs) {
                    c.offset = offset;
                    c.samples = 1;
                } else if (!catching_up && ++c.samples == 3) {
                    // Count the first arrival of each pair. Its queued
                    // partner neither confirms nor erases that evidence.
                    return Continuity::phase_change;
                }
                return Continuity::suspect;
            }
        }
        const auto residual = arrival_delta_ns - delta_ns;
        const auto late_threshold = delta_ns > kLatePhoneGapNs ? kPhaseToleranceNs : kAmbiguousGapNs;
        if (residual < -kPhaseToleranceNs && offset < least - kPhaseToleranceNs) {
            candidate_ = Candidate{offset, least - kPhaseToleranceNs};
        } else if (residual > late_threshold && offset > least + late_threshold) {
            candidate_ = Candidate{offset, least + late_threshold};
        }
        return candidate_ ? Continuity::suspect : Continuity::steady;
    }

    // `spacing`: the least time after the content time before.
    [[nodiscard]] std::int64_t restart(std::uint64_t phone_us, std::int64_t arrival_ns,
                                       std::int64_t spacing = 1, std::int64_t max_lead_ns = 0) noexcept {
        reset();
        last_phone_us_ = phone_us;
        origin_ns_ = arrival_ns;
        if (last_content_) {
            origin_ns_ = std::max(origin_ns_, std::min(*last_content_ + spacing, arrival_ns + max_lead_ns));
        }
        phone_ns_ = 0;
        envelope_ns_ = 0;
        stats_.drift_ns = 0;
        window_.clear();
        window_.note(0, arrival_ns - origin_ns_);
        return origin_ns_;
    }

    [[nodiscard]] std::int64_t envelope_time(std::uint64_t phone_us, std::int64_t arrival_ns,
                                             std::int64_t max_lead_ns, bool watch_steps,
                                             bool retain_mapping) noexcept {
        if (last_phone_us_ == 0) { return restart(phone_us, arrival_ns, 1, max_lead_ns); }
        // Modular difference: a counter that wraps at 2^64 keeps advancing.
        const auto delta_us = static_cast<std::int64_t>(phone_us - last_phone_us_);
        const auto arrival_delta_ns = arrival_ns - last_arrival_ns_;
        if (delta_us <= 0 || delta_us > kMaxDeltaUs) {
            // Measure the residual before restart clears the old mapping. Use
            // microseconds here so even an implausible phone delta fits.
            const auto elapsed_us = arrival_delta_ns / 1'000;
            constexpr auto tolerance_us = kPhaseToleranceNs / 1'000;
            const bool phase_change = watch_steps && (delta_us < elapsed_us - tolerance_us
                                                  || delta_us > elapsed_us + tolerance_us);
            const auto stamped = restart(phone_us, arrival_ns, 1, max_lead_ns);
            if (phase_change) { continuity_ = Continuity::phase_change; }
            return stamped;
        }
        const auto delta_ns = delta_us * 1'000;
        const auto since_origin = arrival_ns - origin_ns_;
        const auto offset = since_origin - (phone_ns_ + delta_ns);
        if (retain_mapping) {
            last_phone_us_ = phone_us;
            phone_ns_ += delta_ns;
            // Backlog is not an observation of the undelayed path. Seed the
            // window when a near-on-time sample finally reaches the receiver.
            if (offset <= envelope_ns_ + kMaxEarlyNs) {
                window_.clear();
                window_.note(since_origin, envelope_ns_);
            }
            // Nor is it evidence of a phase change.
            candidate_.reset();
            ++stats_.paced;
            return std::min(origin_ns_ + phone_ns_ + envelope_ns_, arrival_ns + max_lead_ns);
        }
        const auto least = window_.least(since_origin);
        if (watch_steps) {
            // A gap can age out the entire window before this frame arrives.
            const auto prior_least = least ? least : window_.least(last_arrival_ns_ - origin_ns_);
            if (prior_least) { continuity_ = observe_phase(offset, *prior_least, delta_ns, arrival_delta_ns); }
        }
        if (continuity_ == Continuity::phase_change || !least || offset > envelope_ns_ + kMaxLateNs) {
            const auto continuity = continuity_;
            const auto stamped = restart(phone_us, arrival_ns, 1, max_lead_ns);
            if (continuity != Continuity::steady) { continuity_ = Continuity::phase_change; }
            return stamped;
        }
        if (offset < *least - kMaxEarlyNs) {
            const auto continuity = continuity_;
            const auto stamped = restart(phone_us, arrival_ns, std::min(delta_ns, spacing_ns_), max_lead_ns);
            if (continuity == Continuity::suspect) { continuity_ = Continuity::phase_change; }
            return stamped;
        }
        last_phone_us_ = phone_us;
        if (delta_ns <= kMaxEarlyNs) { spacing_ns_ = delta_ns; }
        phone_ns_ += delta_ns;
        if (continuity_ == Continuity::steady) { window_.note(since_origin, offset); }
        const auto lead = std::clamp<std::int64_t>(*last_content_ - arrival_ns, 0, max_lead_ns);
        const auto quarter = delta_ns / kFallShare;
        const auto fall = max_lead_ns == 0 ? delta_ns
            : quarter + static_cast<std::int64_t>(static_cast<double>(delta_ns - quarter)
                                                  * static_cast<double>(lead) / static_cast<double>(max_lead_ns));
        const auto target = candidate_ ? *least : std::min(*least, offset);
        envelope_ns_ += std::clamp(target - envelope_ns_, -fall, delta_ns / kRiseShare);
        // content <= arrival + max_lead
        envelope_ns_ = std::min(envelope_ns_, offset + max_lead_ns);
        stats_.drift_ns = envelope_ns_;
        ++stats_.paced;
        return origin_ns_ + phone_ns_ + envelope_ns_;
    }

    std::uint64_t last_phone_us_{};
    std::optional<std::int64_t> last_content_;
    std::int64_t spacing_ns_{1}; // the newest ordinary phone spacing
    std::int64_t origin_ns_{};   // content time of the frame the mapping started at
    std::int64_t phone_ns_{};    // phone time since that frame
    std::int64_t envelope_ns_{}; // content = origin + phone time + envelope
    std::int64_t last_arrival_ns_{};
    core::LeastWindow window_{}; // of arrival - origin - phone time
    std::optional<Candidate> candidate_{};
    Continuity continuity_{};
    Stats stats_{};
};

} // namespace aa::wired_receiver
