// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/core/LeastDelayWindow.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace aa::display {

// #85 PR 7 (docs/gpu-video.md §12): presentation pacing on the consumer side.
//
// The receiver's content-time release (#256) is the only jitter hold. The
// presenter holds nothing: it keeps one pending frame (a one-slot mailbox), a
// newer frame replaces an undrawn one, and each pass draws the newest frame.
// This class does not change that; it accounts for it. It is Qt-free, owns no
// frames and is not thread-safe: every call comes from one thread, or is
// serialised by the owner.
//
// Schedule. A frame's timestamp is its content time on the receiver's
// monotonic clock (#256), which is this process's clock too. The receiver
// releases it at content time + hold, so its scheduled deadline here is
//     scheduled_ns + baseline,
// where the baseline is the least (offer time - scheduled_ns) of the last 4 s:
// the hold plus the least socket and decode delay, as a frame on time sees
// it. Staleness is judged against that deadline, never against the frame's
// own arrival, so frames released together because they were late still count
// as late.
//
// Discontinuities. The baseline restarts on a timestamp that does not
// increase (a new stream or session). It also follows a schedule that moved
// later (a longer hold, a re-anchored content clock): at least kRebaseFrames
// frames over at least 500 ms, each later than the baseline by more than one
// refresh, at a lateness that stays within half a refresh of the first one,
// and each keeping the content cadence (its arrival step is within half a
// refresh of its timestamp step). Those are not late. A late burst is not a
// move: it arrives faster than its timestamps and its lateness drains, so
// #259's withheld video stays late. A schedule that moves earlier needs no
// rule: the least delay follows it at once.
//
// Supersession causes, judged when a pending frame A is replaced by B:
//   presenter_stall  the presenter has owed a pass for 1.5 refreshes: none
//                    since the oldest frame offered after its last pass (the
//                    renderer, swap wait or GUI thread did not keep up). When
//                    frames come less than 1.5 refreshes apart, the first
//                    frame lost in a stall is judged by the rules below; the
//                    next ones are stalls;
//   late             A arrived more than one refresh after its deadline: part
//                    of a late burst;
//   source_burst     the schedule put B less than half a refresh after A;
//   phase_collision  both on schedule and spaced, but no pass fell between
//                    them: the feed's phase against the presenter's.
// The first that applies is the cause.
class PresentationPacing final {
public:
    static constexpr std::int64_t kDefaultRefreshNs = 16'666'667;
    static constexpr int kRebaseFrames = 8;

    enum class Cause : std::uint8_t { presenter_stall, late, source_burst, phase_collision };

    struct Superseded final {
        std::uint64_t frame{};
        std::uint64_t by_frame{};
        std::int64_t scheduled_ns{};
        std::int64_t deadline_ns{};
        std::int64_t offered_ns{};
        std::int64_t replaced_ns{};
        Cause cause{};
    };

    struct Presented final {
        std::uint64_t frame{};
        std::int64_t deadline_ns{};
        std::int64_t late_ns{}; // drawn - deadline; may be negative
        bool late{};            // more than one refresh after the deadline
    };

    struct Stats final {
        std::uint64_t offered{};
        std::uint64_t presented{};
        std::uint64_t superseded{};
        std::uint64_t presenter_stall{};
        std::uint64_t late_superseded{};
        std::uint64_t source_burst{};
        std::uint64_t phase_collision{};
        std::uint64_t late{};          // presented more than one refresh after the deadline
        std::int64_t late_max_ns{};    // since the last take_summary()
        std::uint64_t rebases{};       // schedule moved (see above)
        std::uint64_t restarts{};      // timestamp did not increase
    };

    // The presenter's pass interval (the panel's refresh). Non-positive values
    // keep the default.
    explicit PresentationPacing(std::int64_t refresh_ns = kDefaultRefreshNs) noexcept;
    void set_refresh_ns(std::int64_t refresh_ns) noexcept;
    [[nodiscard]] std::int64_t refresh_ns() const noexcept { return refresh_ns_; }

    // A decoded frame enters the mailbox at now_ns. Returns the record of the
    // undrawn frame it replaced, if any.
    std::optional<Superseded> offer(std::uint64_t frame, std::int64_t scheduled_ns, std::int64_t now_ns);

    // A presenter pass completed at now_ns (every pass, also repaints with no
    // new frame). Returns the frame it presented, if a new one was pending.
    std::optional<Presented> pass(std::int64_t now_ns);

    // The stream ended (idle, unavailable, a new session): forget the pending
    // frame and the schedule. Counters are kept.
    void reset() noexcept;

    [[nodiscard]] const Stats& stats() const noexcept { return stats_; }

    // At most once per interval_ns, and only when frames were offered since
    // the last one: a `video_pacing` JSON line (cumulative counters, plus the
    // largest lateness since the previous summary).
    std::optional<std::string> take_summary(std::int64_t now_ns, std::int64_t interval_ns = 1'000'000'000);

    static std::string_view cause_name(Cause cause) noexcept;
    static std::string superseded_json(const Superseded& record);

private:
    struct Pending final {
        std::uint64_t frame{};
        std::int64_t scheduled_ns{};
        std::int64_t deadline_ns{};
        std::int64_t offered_ns{};
    };

    [[nodiscard]] std::int64_t deadline_for(std::int64_t scheduled_ns, std::int64_t now_ns);

    std::int64_t refresh_ns_;
    core::LeastWindow window_{};
    bool window_empty_{true};
    std::optional<std::int64_t> last_scheduled_ns_{};
    std::int64_t last_offered_ns_{};
    // Frames in a row that are late at a steady lateness and keep the content
    // cadence: a candidate schedule move.
    struct Run final {
        int frames{};
        std::int64_t start_ns{};
        std::int64_t first_excess{};
        std::int64_t least_delay{};
    } run_{};
    std::optional<Pending> pending_{};
    std::int64_t waiting_since_ns_{}; // offer time of the oldest frame not drawn since the last pass
    Stats stats_{};
    std::optional<std::int64_t> last_summary_ns_{};
    std::uint64_t offered_at_summary_{};
};

} // namespace aa::display
