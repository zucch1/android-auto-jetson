// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/config/ContentMargins.hpp>
#include <aa/config/Screen.hpp>
#include <aa/core/Result.hpp>
#include <aa/ipc/Control.hpp>

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>

namespace aa::ipc {

class VideoSettings;
class DisplaySettings;

// How a saved setting reaches the running phone session when the consumer
// calls ApplySettingsNow (#221, contract 1.10.0). Without that call every
// setter still waits for the next phone session (or, for the video path, the
// next StartProjection). Measured on the A26 (live-reconfiguration spike):
//   live      : sent in the session, no picture loss (content and stable
//               content insets, UpdateUiConfig 0x8009).
//   live_gap  : changed in the session with a short picture gap (the video
//               path: the display reopens its decoder at a keyframe the
//               receiver forces with a focus transition, ~0.7-1.6 s).
//   reconnect : needs a new phone session (density, real density, pixel
//               aspect, stream margins, the video profile, and the non-live
//               runtime settings of 1.11.0). ApplySettingsNow
//               batches them into one controlled session restart (~4 s).
enum class ApplyClass { live, live_gap, reconnect };

[[nodiscard]] constexpr std::string_view to_string(ApplyClass value) noexcept {
    switch (value) {
    case ApplyClass::live: return "live";
    case ApplyClass::live_gap: return "live_gap";
    case ApplyClass::reconnect: return "reconnect";
    }
    return "reconnect";
}

// The class of one SetDisplayDescription key or field name (content_insets,
// stable_content_insets and their .top/.bottom/.left/.right keys are live;
// every other field is reconnect).
[[nodiscard]] ApplyClass display_field_apply_class(std::string_view field) noexcept;

// Applies the saved video and display settings to the running projection on
// request (ApplySettingsNow). Owned by the packaged supervisor's control loop,
// on the same thread as ControlService.
//
// - Live insets go out at once in one UpdateUiConfig carrying only the
//   content and stable content insets. They are checked against the running
//   session's stream with its current content margins, so the #344 pane floor
//   and the screen rules hold on the phone. The phone's echo confirms them.
// - A changed video path switches inside the projection: the plan the display
//   reads changes now, and the next RequestIdrRecovery from the display
//   forces a focus-transition keyframe (the A26 ignores a plain IDR request).
//   Every path switches live, nvdec_cpu after gpu_zero_copy too (#354 fixed
//   the display's decoder teardown). The saved path never changes.
// - Every reconnect-class change (description fields, the profile, a content
//   margin request that is restart_required) shares ONE controlled session
//   restart. At most one restart is in flight. A request during a restart that
//   the new session already includes is absorbed; one that arrives after the
//   new session started is coalesced into at most one follow-up restart.
//
// The outcome is a token from apply(), the status() keys and one finished()
// call per batch that ran something or that a call answered with applying
// (DiagnosticEvent settings_applied, settings_apply_partial,
// settings_apply_failed or settings_apply_deferred). A batch that only
// deferred, and that no call answered with applying, settles as
// next_session without a finished() call.
// Nothing here carries an identifier.
class LiveApply final {
public:
    using Clock = std::chrono::steady_clock;
    // The phone echoes insets in 14-65 ms; the worker gives up after 750 ms.
    static constexpr auto kInsetsTimeout = std::chrono::milliseconds{3'000};
    // 6 of 7 spike restarts projected again within 4.3 s, one after 10.8 s.
    static constexpr auto kRestartTimeout = std::chrono::milliseconds{30'000};
    // The display reports its reopened path at the forced keyframe.
    static constexpr auto kPathTimeout = std::chrono::milliseconds{20'000};
    // Insets planned while the session runs no stream yet wait this long for
    // the phone to start one (a spike restart projected within 4.3 s).
    static constexpr auto kStreamWaitTimeout = std::chrono::milliseconds{30'000};
    // Automatic restarts for runtime settings that changed again after a
    // replacement run read them, per batch, within its kRestartTimeout.
    static constexpr unsigned kMaxRestartFollowUps = 3;

    struct Ports final {
        // Queues one live UpdateUiConfig with these insets on the running
        // session, for the stream they were checked against. The answer
        // arrives through insets_result() with the request's id.
        std::function<core::Result<void>(const config::LiveInsetsRequest&)> send_insets{};
        // Ends the running phone session so a new one starts with the saved
        // settings, keeping projection requested. False: not possible now.
        std::function<bool()> restart{};
        // A batch that started live work, or that a call answered with
        // applying, settled: "applied", "partial" (some parts applied live,
        // the rest waits for the next projection), "failed", "cancelled" or
        // "next_session" (an applying batch whose live work went away and
        // only a deferral is left). Not called for a batch that only deferred
        // and whose calls replied next_session.
        std::function<void(std::string_view)> finished{};
        // Runtime settings (#221, 1.11.0): true while a non-live runtime
        // setting of the running transport differs from what its session
        // read. Such a change joins the controlled restart.
        std::function<bool()> runtime_restart_pending{};
        // RuntimeSettings::session_generation: moves when a new transport run
        // has read its runtime settings. A restart started while no phone
        // session runs (the wireless run waits for a phone) is done then.
        std::function<std::uint64_t()> runtime_session{};
    };

    enum class Reply { next_session, nothing_to_apply, applying };

    LiveApply(VideoSettings& video, DisplaySettings& display, config::ContentMargins& margins, Ports ports);

    // ApplySettingsNow. `projecting`: the consumer's projection is requested.
    [[nodiscard]] Reply apply(std::optional<Viewport> viewport, bool projecting, Clock::time_point now);
    // GetApplyStatus.
    [[nodiscard]] std::map<std::string, std::string> status() const;
    // Drives completion and timeouts; call from every control-loop turn,
    // after recording the turn's session answers.
    void tick(std::optional<Viewport> viewport, Clock::time_point now);
    // The running session's answer to the send_insets() request `id`. Only
    // the request in flight counts; a late or foreign answer is ignored.
    // Records the answer; the batch settles at the next tick().
    void insets_result(std::uint32_t id, bool applied, Clock::time_point now);
    // The phone link under the running session was replaced inside the
    // session (a wired worker's USB reconnect). Insets confirmed on the old
    // link are gone and a request in flight cannot be confirmed: the insets
    // this open batch applies or applied wait for link_advertised() and a
    // running stream, at most kStreamWaitTimeout from the first reset, then
    // fail with link_reset.
    // They also fail with link_reset when that phone session ends or is
    // replaced first. Nothing is sent again.
    void link_reset(Clock::time_point now);
    // The new link sent its service discovery advertising these insets
    // (#361). ContentMargins::advertised() reports them from now on, and a
    // waiting insets part is applied when, on the running stream, they are
    // the latest plan, failed with link_reset otherwise (it keeps waiting
    // while no stream runs). Records only; the batch settles at the next
    // tick().
    void link_advertised(std::optional<config::ScreenInsets> content, std::optional<config::ScreenInsets> stable,
                         Clock::time_point now);
    // A path switch waits for its keyframe: RequestIdrRecovery forces one.
    [[nodiscard]] bool path_switch_waiting() const noexcept { return path_.state == State::in_progress; }
    // The projection stopped (StopProjection, mode or transport change,
    // unregister): whatever is in flight is cancelled and the batch settles
    // as cancelled (finished("cancelled") once). Saved values stay.
    void end_projection();
    // The consumer unregistered: also forget the last outcome.
    void forget();

    [[nodiscard]] static std::string_view to_string(Reply) noexcept;
    // The DiagnosticEvent for a finished() outcome: settings_applied (info),
    // settings_apply_partial (info: some parts applied live, the rest waits
    // for the next projection), settings_apply_deferred (info: a batch a call
    // answered with applying ended with only a deferral) or
    // settings_apply_failed (warning: failed or cancelled).
    struct Diagnostic final {
        bool warning;
        std::string_view name;
    };
    [[nodiscard]] static Diagnostic diagnostic_for(std::string_view outcome) noexcept;

private:
    enum class State { none, in_progress, applied, failed, deferred, cancelled };
    enum class Outcome { none, applied, partial, next_session, failed, cancelled };
    [[nodiscard]] static std::string_view outcome_name(Outcome) noexcept;
    [[nodiscard]] static std::string_view state_name(State, bool restart) noexcept;
    [[nodiscard]] bool needs_restart(std::optional<Viewport>) const;
    // Target insets for the selected stream when they differ from the running
    // session's (nullopt: nothing to send).
    struct Insets final {
        config::ScreenInsets content{}, stable{};
        friend bool operator==(const Insets&, const Insets&) = default;
    };
    // The phone session (VideoSettings::phone_generation) and the link under
    // it (the number of link_reset() calls in that session; the wired worker
    // counts its link resets the same way and refuses a request for another
    // link). Every insets request and target belongs to one.
    struct SessionKey final {
        std::uint64_t generation{};
        std::uint32_t link{};
        friend bool operator==(const SessionKey&, const SessionKey&) = default;
    };
    // Live insets are reconciled (review of #356 round 5): the latest planned
    // target (`desired`) goes out whenever nothing is in flight, a stream is
    // selected and it differs from what the phone is known to lay out.
    struct Desired final {
        Insets reference{};
        SessionKey session{};
        std::uint64_t seq{};
        Clock::time_point stream_deadline{};
    };
    struct InFlight final {
        std::uint32_t id{};
        Insets target{};
        config::ScreenExtent stream{};
        SessionKey session{};
        std::uint64_t seq{};  // the Desired it carries
        Clock::time_point deadline{};
    };
    // What the phone lays out for one session and link, as far as answers
    // tell: confirmed insets on a stream, or unknown after a request without
    // an answer. For any other key the phone has the screen its session
    // advertised.
    struct PhoneInsets final {
        SessionKey session{};
        std::optional<Insets> confirmed{};
        config::ScreenExtent stream{};
    };
    // The latest request the worker got (live or discovery-only): a new
    // link advertises its discovery insets once the worker has read it.
    struct Sent final {
        Insets discovery{};  // in the advertised primary's pixels
        std::uint64_t generation{};
    };
    // Discovery insets the worker still has to get (a discovery-only send
    // failed or waits for the request in flight), in reference pixels.
    struct Owed final {
        Insets reference{};
        std::uint64_t generation{};
    };
    // The insets the session's launch screen advertised.
    struct Launch final {
        std::uint64_t generation{};
        std::optional<config::ScreenInsets> content{}, stable{};
    };
    [[nodiscard]] const Launch& launch_insets();
    // Gives the worker `reference` as its discovery insets when its latest
    // differ, without a live send (the phone already lays them out). A send
    // that fails, or that would overwrite the request in flight, is retried
    // by flush_discovery() from every tick().
    void update_discovery(const Insets& reference);
    void flush_discovery();
    // One part of a batch and why it failed or was deferred.
    struct Axis final {
        State state{State::none};
        std::string reason{};
    };
    [[nodiscard]] SessionKey session_key() const;
    // The insets axis of the open batch, derived (see insets_engaged_).
    void derive_insets();
    [[nodiscard]] std::optional<config::ScreenExtent> selected_stream() const;
    // What the phone last reported it lays out on `stream`, in its pixels: a
    // live echo for that stream, else the screen the current link advertised
    // (nullopt: unknown, or confirmed only on another stream).
    [[nodiscard]] std::optional<Insets> phone_on(config::ScreenExtent stream) const;
    // The stream insets are compared on: the running one. Only a part that
    // never touched the phone falls back, without a stream, to the stream of
    // the phone's last report (to decide that there is nothing to send).
    [[nodiscard]] std::optional<config::ScreenExtent> compare_stream() const;
    // The one comparison (#367 round 8): `reference` scaled to
    // compare_stream() equals phone_on() for it.
    [[nodiscard]] bool phone_has(const Insets& reference) const;
    // The planned insets in the reference stream's pixels (the first
    // supported extent), and scaled to `to`.
    [[nodiscard]] std::optional<Insets> reference_insets(std::optional<Viewport>) const;
    [[nodiscard]] Insets scaled(const Insets& reference, config::ScreenExtent to) const;
    void begin_batch();
    void start_restart(Clock::time_point now);
    // Records the planned insets as the desired target, if they differ from
    // what the phone has or anything is pending.
    void plan_insets(std::optional<Viewport>, Clock::time_point now);
    // The one place live insets move: expires work for a gone session or
    // link, times out the request in flight and the relink wait, settles the
    // relink wait once a stream runs, makes the target due again when the
    // phone has no evidence of it for the running stream, and sends or
    // settles `desired`.
    // `dispatch` false: only expire and time out (ApplySettingsNow plans its
    // own target before anything goes out).
    void reconcile_insets(Clock::time_point now, bool dispatch = true);
    void send_desired(config::ScreenExtent stream, Clock::time_point now);
    void fail_insets(std::string_view reason);
    // The reason GetApplyStatus shows: the first failed part's, otherwise the
    // deferral's. Parts that applied or were cancelled carry none.
    [[nodiscard]] std::string reason() const;
    void finish_if_done();

    VideoSettings& video_;
    DisplaySettings& display_;
    config::ContentMargins& margins_;
    Ports ports_;

    Axis insets_{};
    Axis path_{};
    Axis restart_{};
    bool batch_{};
    bool batch_cancelled_{};
    Outcome last_{Outcome::none};
    Clock::time_point path_deadline_{}, restart_deadline_{};
    std::optional<Desired> insets_desired_{};
    std::optional<InFlight> insets_in_flight_{};
    std::optional<PhoneInsets> phone_insets_{};
    std::optional<Sent> last_sent_{};
    std::optional<Launch> launch_{};
    std::optional<Owed> discovery_owed_{};
    // The insets part waits for the replaced link's advertisement, from the
    // phone session it was reset in (#367 round 3): another session's
    // reports never settle it. Once advertised, it settles when a stream runs.
    struct LinkWait final {
        Clock::time_point deadline{};
        SessionKey session{};
        bool advertised{};
    };
    std::optional<LinkWait> link_wait_{};
    // The latest insets plan (reference pixels), also one that needed no send.
    std::optional<Insets> insets_target_{};
    std::uint32_t next_insets_id_{1};
    std::uint64_t next_desired_seq_{1};
    std::uint64_t link_generation_{};
    std::uint32_t link_count_{};
    // The batch's insets part (#367 rounds 6 and 8). Its state is derived in
    // derive_insets() from one comparison (phone_has(): the target on the
    // running stream against what the phone last reported for it), the work
    // pending (a relink wait or a desired target) and these: whether the part
    // touched the phone (a send, a relink wait or a failure; a target never
    // sent and reverted leaves no key), the phone session it belongs to, and
    // its latest failure. An engaged part never disappears: without evidence
    // for the running stream it is due again (pending) or failed.
    bool insets_engaged_{};
    std::uint64_t insets_generation_{};
    std::optional<std::string> insets_failure_{};
    // A call answered this open batch with applying: it ends with an event.
    bool replied_applying_{};
    std::uint64_t path_attempt_{};
    // The last path attempt in this projection got no report in time: the
    // next apply tries it again.
    bool path_timed_out_{};
    std::uint64_t restart_generation_{};
    // The phone session a fallback from zero copy already asked to replace.
    std::optional<std::uint64_t> fallback_generation_{};
    // The restart was started with no phone session, for runtime settings
    // only: it is done when the new run read them (runtime_session moved).
    bool restart_without_phone_{};
    unsigned restart_follow_ups_{};
    std::uint64_t restart_runtime_session_{};
    [[nodiscard]] bool runtime_pending() const {
        return ports_.runtime_restart_pending && ports_.runtime_restart_pending();
    }
    [[nodiscard]] std::uint64_t runtime_session() const {
        return ports_.runtime_session ? ports_.runtime_session() : 0;
    }
    // The restart in flight reached a new session (or, without a phone, a new run).
    [[nodiscard]] bool restart_reached_new_session() const;
    bool restart_again_{};
};

} // namespace aa::ipc
