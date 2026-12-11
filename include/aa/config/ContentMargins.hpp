// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/config/Screen.hpp>
#include <aa/core/Result.hpp>

#include <chrono>
#include <functional>
#include <cstdint>
#include <mutex>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

namespace aa::config {

// Apply now (#221): one live content/stable insets update, for the stream it
// was checked against. `id` correlates the session's answer with the request.
struct LiveInsetsRequest final {
    std::uint32_t id{};
    ScreenExtent stream{};
    ScreenInsets content{};
    ScreenInsets stable{};
    // The link it was planned for: link resets seen in this phone session
    // (#356 round 5). The wired worker refuses it on any other link.
    std::uint32_t link{};
    // The same insets in the pixels of the primary stream the session
    // advertised (#361): a wired worker advertises the latest of these on
    // every new link inside the session.
    ScreenInsets discovery_content{};
    ScreenInsets discovery_stable{};
    // Only the discovery insets: nothing is sent live and no answer comes
    // (the phone already lays out these insets on its stream; #367).
    bool discovery_only{};
};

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
    // One stream list exactly as a receiver offers it to the phone: the first
    // stream is the primary the startup screen is given in, and the phone may
    // select any of them. Each receiver passes every offer its own offer
    // builder can produce (#335), so a request is checked against what is
    // really sent rather than against guessed stream orders.
    using Offer = std::vector<ScreenExtent>;
    enum class Outcome { idle, next_session, pending, applied_live, not_acknowledged, restart_required };
    struct Status {
        Outcome outcome;
        std::optional<Geometry> effective;
        // The last session start fell back to the baseline because its offer
        // was not declared or the stored request did not keep the floor in
        // it. Cleared by the next accepted request or a session start that
        // advertises it.
        bool skipped{};
        // Stream (width/height) margins of the session's screen description,
        // scaled to `effective->extent`. Zero without a selected stream (#221).
        std::uint32_t width_margin{};
        std::uint32_t height_margin{};
        // The last session start was refused: even the screen it would have
        // advertised missed the pane floor in its offer (review of #351).
        // Cleared by the next session start that is not refused, an accepted
        // request or a new baseline.
        bool refused{};
    };

    // `baseline` is given in the first offer's primary pixels. Empty offers
    // are ignored; with none, every request is refused.
    ContentMargins(Screen baseline, std::vector<Offer> offers);
    [[nodiscard]] core::Result<Outcome> set(Geometry, Clock::time_point);
    [[nodiscard]] Status status(Clock::time_point);

    // Replaces the baseline screen the next begin() starts from (#221 phase
    // 4: the consumer's display description), given like the constructor's
    // in the first offer's primary pixels. Refused with invalid_argument,
    // leaving the baseline unchanged, unless the screen, with the stored
    // margin request if any, keeps the pane floor for every offer this
    // receiver can send (invalid_offered_screen). A running session keeps
    // the screen it advertised.
    [[nodiscard]] core::Result<void> set_baseline(Screen);
    [[nodiscard]] core::Result<void> check_baseline(const Screen&);
    // As set_baseline() for the same description re-resolved at session
    // start (automatic density follows the viewport). Unlike a new
    // description, it leaves Status::refused as it is.
    [[nodiscard]] core::Result<void> refresh_baseline(Screen);
    // Every stream in any offer, first-seen order; front() is the reference
    // extent the baseline is given in. Empty when there are no offers.
    [[nodiscard]] const std::vector<ScreenExtent>& supported() const noexcept { return supported_; }
    struct Advertised {
        ScreenExtent primary;
        Screen screen;
    };
    // The screen the current session start advertised, in its primary's pixels.
    [[nodiscard]] std::optional<Advertised> advertised();
    // A link that replaced another inside the running session advertised
    // these insets with the same screen otherwise (a wired worker's USB
    // reconnect, #361): advertised() reports them from now on.
    void readvertise_insets(std::optional<ScreenInsets> content, std::optional<ScreenInsets> stable);

    // Take the startup snapshot for the offer this session really sends, in
    // its primary's pixels. The requested margins are advertised only when
    // that offer is one of the constructor's offers and the snapshot keeps the
    // pane floor for every stream in it; otherwise the baseline alone is
    // advertised, so an unchecked offer can never carry a small pane, and
    // status() reports the request as skipped. Returns nullopt, and the
    // caller must not send the offer, when even the screen it would advertise
    // misses the floor for a stream in the offer (fail closed). A second
    // begin() with the same offer before end() is a rediscovery on the same
    // link: it advertises exactly the screen the first one did, margins
    // included. A
    // managed wired worker can use the snapshot at launch but cannot take a
    // live request.
    [[nodiscard]] std::optional<Screen> begin(std::span<const ScreenExtent> offer, bool live = true);
    // Called, outside the lock, each time begin() refuses an offer.
    void set_refusal_observer(std::function<void()>);
    // Status::refused without the rest of the status.
    [[nodiscard]] bool refused();
    void select(std::optional<ScreenExtent>);
    void end();

    // Apply now (#221): why live content/stable insets for `stream` would
    // break the screen rules or the pane floor on the phone, laid out as it
    // lays them out (the session's advertised screen scaled to `stream`, with
    // the content margins in effect there). Empty: they are fine. The
    // supervisor checks before it asks; the session checks again right before
    // it sends, against the stream really running.
    [[nodiscard]] std::string_view live_insets_problem(ScreenExtent stream, ScreenInsets content,
                                                       ScreenInsets stable);

    [[nodiscard]] std::optional<ScreenInsets> take(Clock::time_point);
    void sent_failed();
    void acknowledge(const ScreenInsets&, Clock::time_point);

private:
    void expire(Clock::time_point);
    void fail_pending();
    [[nodiscard]] std::optional<Screen> begin_locked(std::span<const ScreenExtent> offer, bool live);
    [[nodiscard]] bool startup_valid(const Screen& baseline, const std::optional<Geometry>& request) const;
    // Only the stream margins of the screen at `to`: the session's when one
    // has started, otherwise the baseline's.
    [[nodiscard]] Screen stream_margins(ScreenExtent to) const;
    // The screen select() carries an echoed geometry to.
    [[nodiscard]] Screen carried(Geometry echoed, ScreenExtent to) const;

    Screen baseline_;
    const std::vector<Offer> offers_;
    // Every stream in any offer, first-seen order; supported_.front() is the
    // baseline's reference extent.
    const std::vector<ScreenExtent> supported_;
    std::mutex mutex_;
    std::optional<Geometry> requested_;
    std::optional<Geometry> effective_;
    std::optional<Geometry> confirmed_;
    std::optional<ScreenExtent> primary_;
    // The offer begin() took for this link: every stream select() can carry
    // an echoed geometry to.
    std::vector<ScreenExtent> active_;
    Screen advertised_;
    // The baseline the link's first begin() used; cleared by end().
    std::optional<Screen> link_baseline_;
    // What the link's first accepted begin() advertised, for a second
    // discovery with the same offer; cleared by end().
    struct Link {
        std::vector<ScreenExtent> offer;
        Screen screen;
        bool skipped{};
        std::optional<Geometry> request;
    };
    std::optional<Link> link_;
    std::function<void()> on_refused_;
    bool refused_{};
    Outcome outcome_{Outcome::idle};
    Clock::time_point deadline_{};
    bool live_{};
    bool sent_{};
    bool unacknowledged_{};
    bool skipped_{};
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
