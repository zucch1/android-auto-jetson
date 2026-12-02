// SPDX-License-Identifier: GPL-3.0-or-later
#include <aa/display/PresentationPacing.hpp>

#include <algorithm>
#include <cstdio>
#include <cstdlib>

namespace aa::display {

namespace {

// A schedule move must hold this long, at this steady a lateness, before the
// baseline follows it; a burst that drains loses lateness frame by frame.
constexpr std::int64_t kRebaseSpanNs = 500'000'000;

std::string ms(std::int64_t ns) {
    char text[32];
    std::snprintf(text, sizeof text, "%.1f", static_cast<double>(ns) / 1e6);
    return text;
}

} // namespace

PresentationPacing::PresentationPacing(std::int64_t refresh_ns) noexcept : refresh_ns_(kDefaultRefreshNs) {
    set_refresh_ns(refresh_ns);
}

void PresentationPacing::set_refresh_ns(std::int64_t refresh_ns) noexcept {
    if (refresh_ns > 0) { refresh_ns_ = refresh_ns; }
}

std::int64_t PresentationPacing::deadline_for(std::int64_t scheduled_ns, std::int64_t now_ns) {
    const std::int64_t delay = now_ns - scheduled_ns;
    if (last_scheduled_ns_ && scheduled_ns <= *last_scheduled_ns_) {
        window_.clear();
        window_empty_ = true;
        run_ = {};
        ++stats_.restarts;
    }
    std::optional<std::int64_t> baseline;
    if (!window_empty_) { baseline = window_.least(now_ns); }
    if (baseline) {
        const std::int64_t excess = delay - *baseline;
        const bool cadence = last_scheduled_ns_ &&
            std::llabs((now_ns - last_offered_ns_) - (scheduled_ns - *last_scheduled_ns_)) <= refresh_ns_ / 2;
        if (excess <= refresh_ns_) {
            run_ = {};
        } else if (run_.frames > 0 && cadence && std::llabs(excess - run_.first_excess) <= refresh_ns_ / 2) {
            ++run_.frames;
            run_.least_delay = std::min(run_.least_delay, delay);
        } else {
            run_ = {1, now_ns, excess, delay};
        }
        if (run_.frames >= kRebaseFrames && now_ns - run_.start_ns >= kRebaseSpanNs) {
            window_.clear();
            window_.note(now_ns, run_.least_delay);
            run_ = {};
            ++stats_.rebases;
        }
    }
    window_.note(now_ns, delay);
    window_empty_ = false;
    const auto least = window_.least(now_ns);
    return scheduled_ns + (least ? *least : delay);
}

std::optional<PresentationPacing::Superseded> PresentationPacing::offer(std::uint64_t frame,
                                                                       std::int64_t scheduled_ns,
                                                                       std::int64_t now_ns) {
    ++stats_.offered;
    const std::int64_t deadline = deadline_for(scheduled_ns, now_ns);
    std::optional<Superseded> replaced;
    if (pending_) {
        const Pending& old = *pending_;
        Cause cause = Cause::phase_collision;
        if (now_ns - waiting_since_ns_ >= refresh_ns_ + refresh_ns_ / 2) {
            cause = Cause::presenter_stall;
            ++stats_.presenter_stall;
        } else if (old.offered_ns - old.deadline_ns > refresh_ns_) {
            cause = Cause::late;
            ++stats_.late_superseded;
        } else if (deadline - old.deadline_ns < refresh_ns_ / 2) {
            cause = Cause::source_burst;
            ++stats_.source_burst;
        } else {
            ++stats_.phase_collision;
        }
        ++stats_.superseded;
        replaced = Superseded{old.frame, frame, old.scheduled_ns, old.deadline_ns, old.offered_ns, now_ns, cause};
    } else {
        waiting_since_ns_ = now_ns;
    }
    pending_ = Pending{frame, scheduled_ns, deadline, now_ns};
    last_scheduled_ns_ = scheduled_ns;
    last_offered_ns_ = now_ns;
    return replaced;
}

std::optional<PresentationPacing::Presented> PresentationPacing::pass(std::int64_t now_ns) {
    if (!pending_) { return std::nullopt; }
    const Pending drawn = *pending_;
    pending_.reset();
    ++stats_.presented;
    const std::int64_t late_ns = now_ns - drawn.deadline_ns;
    const bool late = late_ns > refresh_ns_;
    if (late) { ++stats_.late; }
    stats_.late_max_ns = std::max(stats_.late_max_ns, late_ns);
    return Presented{drawn.frame, drawn.deadline_ns, late_ns, late};
}

void PresentationPacing::reset() noexcept {
    pending_.reset();
    window_.clear();
    window_empty_ = true;
    last_scheduled_ns_.reset();
    run_ = {};
}

std::optional<std::string> PresentationPacing::take_summary(std::int64_t now_ns, std::int64_t interval_ns) {
    if (!last_summary_ns_) {
        if (stats_.offered == 0) { return std::nullopt; }
        last_summary_ns_ = now_ns;
        return std::nullopt;
    }
    if (now_ns - *last_summary_ns_ < interval_ns || stats_.offered == offered_at_summary_) { return std::nullopt; }
    last_summary_ns_ = now_ns;
    offered_at_summary_ = stats_.offered;
    std::string line = "{\"event\":\"video_pacing\",\"refresh_ns\":" + std::to_string(refresh_ns_) +
        ",\"offered\":" + std::to_string(stats_.offered) +
        ",\"presented\":" + std::to_string(stats_.presented) +
        ",\"superseded\":" + std::to_string(stats_.superseded) +
        ",\"superseded_presenter_stall\":" + std::to_string(stats_.presenter_stall) +
        ",\"superseded_late\":" + std::to_string(stats_.late_superseded) +
        ",\"superseded_source_burst\":" + std::to_string(stats_.source_burst) +
        ",\"superseded_phase_collision\":" + std::to_string(stats_.phase_collision) +
        ",\"late\":" + std::to_string(stats_.late) +
        ",\"late_max_ms\":" + ms(stats_.late_max_ns) +
        ",\"rebases\":" + std::to_string(stats_.rebases) +
        ",\"restarts\":" + std::to_string(stats_.restarts) + "}\n";
    stats_.late_max_ns = 0;
    return line;
}

std::string_view PresentationPacing::cause_name(Cause cause) noexcept {
    switch (cause) {
    case Cause::presenter_stall: return "presenter_stall";
    case Cause::late: return "late";
    case Cause::source_burst: return "source_burst";
    case Cause::phase_collision: return "phase_collision";
    }
    return "unknown";
}

std::string PresentationPacing::superseded_json(const Superseded& record) {
    return "{\"event\":\"video_superseded\",\"frame\":" + std::to_string(record.frame) +
        ",\"by_frame\":" + std::to_string(record.by_frame) +
        ",\"scheduled_ns\":" + std::to_string(record.scheduled_ns) +
        ",\"deadline_ns\":" + std::to_string(record.deadline_ns) +
        ",\"offered_ns\":" + std::to_string(record.offered_ns) +
        ",\"replaced_ns\":" + std::to_string(record.replaced_ns) +
        ",\"cause\":\"" + std::string(cause_name(record.cause)) + "\"}\n";
}

} // namespace aa::display
