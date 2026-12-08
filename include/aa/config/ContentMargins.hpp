// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/config/Screen.hpp>
#include <aa/core/Result.hpp>

#include <chrono>
#include <cstdint>
#include <mutex>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

namespace aa::config {

// One owner for the receiver's preference and the phone's current geometry.
// The wired D-Bus dispatcher and the media pump may run on separate threads.
class ContentMargins final {
public:
    using Clock = std::chrono::steady_clock;
    static constexpr auto kReplyTimeout = std::chrono::milliseconds{750};
    // Smallest pane a request may leave, as a fraction of each offered stream
    // size. A26 bench 2026-12-08 (#335): 10 px wide aborted the phone's
    // surfaceflinger and restarted its system server, 1 px wide or tall
    // crashed Maps and the projection process. A quarter width and a third
    // height still laid out with every control reachable.
    static constexpr std::uint32_t kMinPaneWidthDivisor = 4;
    static constexpr std::uint32_t kMinPaneHeightDivisor = 3;
    struct Geometry {
        ScreenExtent extent;
        ScreenInsets margins;
        friend bool operator==(const Geometry&, const Geometry&) = default;
    };
    // Which offers may lead a session. The standalone wired receiver always
    // offers its streams in one fixed order; the packaged service reorders
    // them per phone, so any stream may lead.
    enum class Primary { first, any };
    enum class Outcome { idle, next_session, pending, applied_live, not_acknowledged, restart_required };
    struct Status {
        Outcome outcome;
        std::optional<Geometry> effective;
    };

    ContentMargins(Screen baseline, std::vector<ScreenExtent> supported, Primary primary = Primary::any)
        : baseline_(std::move(baseline)), supported_(std::move(supported)), primary_order_(primary) {}
    [[nodiscard]] core::Result<Outcome> set(Geometry, Clock::time_point);
    [[nodiscard]] Status status(Clock::time_point);

    // Take the startup snapshot in the primary offer's pixels. A managed wired
    // worker can use the snapshot at launch but cannot take a live request.
    [[nodiscard]] Screen begin(ScreenExtent primary, bool live = true);
    void select(std::optional<ScreenExtent>);
    void end();

    [[nodiscard]] std::optional<ScreenInsets> take(Clock::time_point);
    void sent_failed();
    void acknowledge(const ScreenInsets&, Clock::time_point);

private:
    void expire(Clock::time_point);
    void fail_pending();

    const Screen baseline_;
    const std::vector<ScreenExtent> supported_;
    const Primary primary_order_;
    std::mutex mutex_;
    std::optional<Geometry> requested_;
    std::optional<Geometry> effective_;
    std::optional<Geometry> confirmed_;
    std::optional<ScreenExtent> primary_;
    Screen advertised_;
    Outcome outcome_{Outcome::idle};
    Clock::time_point deadline_{};
    bool live_{};
    bool sent_{};
    bool unacknowledged_{};
};

[[nodiscard]] std::string_view content_margins_outcome(ContentMargins::Outcome);

// Field name reported when a screen leaves less than the pane floor above.
inline constexpr std::string_view kSmallPaneField = "pane";

// Checks a screen as it is offered: given in `profiles[0]` pixels, scaled to
// every profile the phone may pick. Besides invalid_screen_field, the drawable
// area (stream minus width/height margin and margins) must keep the
// ContentMargins pane floor; otherwise returns kSmallPaneField. Empty means
// valid. Live SetContentMargins requests and startup options share this rule.
[[nodiscard]] std::string_view invalid_offered_screen(const Screen&, std::span<const ScreenExtent> profiles);

} // namespace aa::config
