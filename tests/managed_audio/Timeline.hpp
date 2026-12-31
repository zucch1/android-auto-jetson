// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "Ledger.hpp"
#include <algorithm>
#include <array>
#include <deque>
#include <functional>
#include <optional>

namespace managed {
// All times except phone timestamps are ns on manual clocks. Bound the
// synthetic phone domain so integer ppm scaling cannot overflow.
struct Mapping {
    Id epoch{}, phone{}, content{}, ppm{};

    Id at(Id us) const {
        return content + (us - phone) * ppm / 1000;
    }
};

class ContentClock {
    static constexpr Id limit = 10'000'000'000'000;
    std::array<Id, 4> last_{};
    std::deque<Mapping> segments_;
    Id epoch_{}, committed_us_{};

public:
    Id epoch() const { return epoch_; }
    void reset() {
        ++epoch_;
        last_ = {};
        committed_us_ = 0;
        segments_.clear();
    }

    // The fake calibration source supplies knots in phone order. Preserve
    // earlier segments for lagging channels. Older history becomes unknown.
    bool calibrate(Id phone, Id ppm) {
        if (!phone || phone > limit || ppm < 900000 || ppm > 1100000 ||
            phone < *std::max_element(last_.begin(), last_.end())) return false;
        Id content = 1;
        if (!segments_.empty()) {
            if (phone <= segments_.back().phone || phone < committed_us_) return false;
            content = segments_.back().at(phone);
        }
        segments_.push_back({epoch_, phone, content, ppm});
        if (segments_.size() > 32) segments_.pop_front();
        return true;
    }

    Mapping stamp(unsigned channel, Id us, Id span_us) {
        if (!us || us > limit) return {};
        if (us < last_[channel]) reset();
        last_[channel] = us;
        for (auto it = segments_.rbegin(); it != segments_.rend(); ++it) {
            if (us >= it->phone) {
                committed_us_ = std::max(committed_us_, us + span_us);
                return *it;
            }
            // A delivery straddling a pre-announced knot cannot be
            // represented by a single slope. Withhold that delivery's time.
            if (us + span_us > it->phone) return {};
        }
        return {};
    }
};

// A snapshot covers one contiguous content/output interval. Endpoints
// encode the mixer's actual rate, including fractional resampling drift.
struct Range {
    Id sampled{}, until{}, first{}, end{}, output{}, through{}, start{}, stop{}, delay{};

    bool valid(Id now) const { return sampled <= now && now < until; }
    Id speaker(Id content) const {
        return start + delay + (content - first) * (stop - start) / (end - first);
    }
};

class Timeline final : public aa::protocol::MessageSink {
    std::function<bool()> live_;
    struct Route {
        std::deque<Range> schedules;
        Range observed{};
    };
    std::array<Route, 2> routes_{};
    Id generation_{}, selected_{}, now_{}, failures_{};
    Mapping video_{};
    Id source_{}, arrived_{}, cue_{};
    bool counted_{}, painted_{}, pending_{};
    Id paints_{}, last_paint_{};

    void clear() {
        routes_ = {};
        selected_ = 0;
        video_ = {};
        pending_ = painted_ = false;
        cue_ = 0;
    }

    std::optional<Id> target(Id content, Id at) const {
        if (!selected_ || !content) return {};
        const auto& ranges = routes_[selected_ - 1].schedules;
        for (auto it = ranges.rbegin(); it != ranges.rend(); ++it) {
            if (it->first <= content && content < it->end) {
                if (!it->valid(at)) return {};
                return it->speaker(content);
            }
        }
        return {};
    }

    Id video_content() const { return video_.epoch ? video_.at(source_) : 0; }

    // The fixture displays the latest frame. When advancing over its
    // deadline, recheck validity at that instant, even on a large tick.
    void present(Id until) {
        const bool live = refresh();
        if (!pending_) return;
        const auto deadline = arrived_ + cap;
        const auto due = live ? target(video_content(), now_) : std::nullopt;
        if (due) {
            if (*due > deadline && !counted_) {
                ++failures_;
                counted_ = true;
            }
            const auto paint = std::max(now_, std::min(*due, deadline));
            if (paint <= until && target(video_content(), paint)) {
                last_paint_ = paint;
                ++paints_;
                painted_ = true;
                pending_ = false;
                return;
            }
        }
        // Never invent a deadline from stale data. Retire a missed frame
        // even if the consumer never sends another schedule.
        if (until > deadline) {
            if (!counted_) ++failures_;
            pending_ = false;
        }
    }

    static constexpr Id cap = 700'000'000;
    ContentClock clock_;

public:
    using Report = std::array<Id, 13>;
    // Bench only (tests/audio_bench): what took effect, never what was only
    // received. Kind 1 or 2 with its range, 3 for a barrier, 0 for a withdrawal.
    std::function<void(Id kind, Id route, const Range&)> changed;

    void begin() {
        clear();
        if (changed) changed(0, 0, {});
        generation_ = now_ = failures_ = paints_ = last_paint_ = 0;
        clock_.reset();
    }
    void lighting(Id content) { cue_ = content; }
    explicit Timeline(std::function<bool()> live) : live_(std::move(live)) {}

    // Host pressure can expire a schedule even while manual time stands
    // still. Keep generation fences, but never revive pre-stall ranges.
    bool refresh() {
        if (live_()) return true;
        if (changed && (!routes_[0].schedules.empty() || !routes_[1].schedules.empty() ||
                        routes_[0].observed.until || routes_[1].observed.until)) changed(0, 0, {});
        routes_ = {};
        return false;
    }
    void advance(Id gap) {
        present(now_ + gap);
        now_ += gap;
    }
    bool calibrate(Id phone, Id ppm) { return clock_.calibrate(phone, ppm); }
    Mapping stamp(unsigned channel, Id us, Id span_us) {
        const auto before = clock_.epoch();
        auto segment = clock_.stamp(channel, us, span_us);
        if (before != clock_.epoch()) {
            clear();
            if (changed) changed(0, 0, {});
            generation_ = 0;
        }
        return segment;
    }
    aa::core::Result<void> on_message(const aa::protocol::MessageView& message) override {
        source_ = message.header.peer_timestamp_us;
        video_ = stamp(3, source_, 0);
        arrived_ = now_;
        counted_ = painted_ = false;
        pending_ = true;
        present(now_);
        return {};
    }

    bool receive(const Report& packet) {
        const auto [kind, route, generation, epoch, sampled, until, first, end,
                    output, through, start, stop, delay] = packet;
        if (!generation || route > routes_.size() || !kind || kind > 3) return false;
        if (epoch != clock_.epoch() || generation < generation_) return true;
        if (kind == 3) {
            // A barrier selects the new route (zero suspends all output).
            if (generation > generation_) {
                routes_ = {};
                generation_ = generation;
                selected_ = route;
                if (changed) changed(3, route, {});
            }
            return true;
        }
        if (!route || generation != generation_ || !selected_ || sampled > now_ ||
            until <= sampled || (kind == 2 && until - sampled > 100'000'000) ||
            first >= end || end - first > 2'000'000'000 ||
            output >= through || start >= stop || stop - start > 2'000'000'000 ||
            delay > 2'000'000'000 || stop > UINT64_MAX - delay ||
            (kind == 2 && stop + delay > sampled)) return false;
        if (!refresh()) return true;
        auto& state = routes_[route - 1];
        const Range range{sampled, until, first, end, output, through, start, stop, delay};
        if (!range.valid(now_)) return true;
        if (kind == 2) {
            if (sampled >= state.observed.sampled && through >= state.observed.through) {
                state.observed = range;
                if (changed) changed(2, route, range);
            }
            return true;
        }

        // Keep output order and the cumulative end when refreshing a
        // queued interval. Its expiry is independent of later intervals.
        auto& history = state.schedules;
        if (history.empty() || through > history.back().through) {
            history.push_back(range);
            if (history.size() > 64) history.pop_front();
        } else {
            auto match = std::find_if(history.begin(), history.end(), [&](const Range& old) {
                return old.output == output && old.through == through &&
                       old.first == first && old.end == end;
            });
            if (match == history.end() || sampled <= match->sampled) return true;
            *match = range;
        }
        if (changed) changed(1, route, range);
        present(now_);
        return true;
    }

    void describe(Fields& fields, bool live) const {
        const auto add = [&](const std::string& key, Id value) {
            fields[key] = std::to_string(value);
        };
        add("clock.epoch", clock_.epoch());
        add("route", selected_);
        add("route.generation", generation_);
        add("video.failures", failures_);
        add("video.paints", paints_);
        add("video.last_paint_ns", last_paint_);
        add("video.epoch", video_.epoch);
        add("video.phone_us", video_.phone);
        add("video.origin_ns", video_.content);
        add("video.ppm", video_.ppm);
        add("video.content_ns", video_content());
        fields["video.hold_ns"] = fields["lighting.due_ns"] = "unknown";

        for (unsigned i = 0; i < routes_.size(); ++i) {
            const auto& state = routes_[i];
            const auto prefix = "route." + std::to_string(i + 1) + ".";
            fields[prefix + "scheduled"] = fields[prefix + "observed"] = "unknown";
            if (!live) continue;
            if (!state.schedules.empty() && state.schedules.back().valid(now_))
                add(prefix + "scheduled", state.schedules.back().through);
            if (state.observed.valid(now_)) add(prefix + "observed", state.observed.through);
        }
        if (!live) return;
        if (auto cue = target(cue_ ? cue_ : video_content(), now_)) add("lighting.due_ns", *cue);
        if (!pending_ && !painted_) return;
        if (auto due = target(video_content(), now_)) {
            const auto paint = std::min(*due, arrived_ + cap);
            add("video.hold_ns", !painted_ && paint > now_ ? paint - now_ : 0);
        }
    }
};
} // namespace managed
