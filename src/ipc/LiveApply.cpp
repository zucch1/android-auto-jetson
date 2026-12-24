// SPDX-License-Identifier: GPL-3.0-or-later
#include <aa/ipc/LiveApply.hpp>

#include <aa/ipc/DisplaySettings.hpp>
#include <aa/ipc/VideoSettings.hpp>

#include <array>
#include <tuple>
#include <utility>

namespace aa::ipc {

ApplyClass display_field_apply_class(std::string_view field) noexcept {
    return field.starts_with("content_insets") || field.starts_with("stable_content_insets")
        ? ApplyClass::live : ApplyClass::reconnect;
}

LiveApply::LiveApply(VideoSettings& video, DisplaySettings& display, config::ContentMargins& margins, Ports ports)
    : video_(video), display_(display), margins_(margins), ports_(std::move(ports)) {}

std::string_view LiveApply::to_string(Reply reply) noexcept {
    switch (reply) {
    case Reply::next_session: return "next_session";
    case Reply::nothing_to_apply: return "nothing_to_apply";
    case Reply::applying: return "applying";
    }
    return "applying";
}

std::string_view LiveApply::state_name(State state, bool restart) noexcept {
    switch (state) {
    case State::none: return {};
    case State::in_progress: return restart ? "restarting" : "pending";
    case State::applied: return "applied";
    case State::failed: return "failed";
    case State::deferred: return "next_projection";
    case State::cancelled: return "cancelled";
    }
    return {};
}

bool LiveApply::needs_restart(std::optional<Viewport> viewport) const {
    if (video_.requested_profile() != video_.session_profile()) return true;
    // 1080p60 is offered only for the paths the display reported (#186, #483),
    // so a path switch can change the offer too.
    if (video_.automatic_offer_stale()) return true;
    if (runtime_pending()) return true;
    // A content margin request the running session cannot take live (the
    // packaged wired worker reads margins only at launch).
    if (margins_.status(Clock::now()).outcome == config::ContentMargins::Outcome::restart_required) return true;
    const auto advertised = margins_.advertised();
    const auto& supported = margins_.supported();
    if (!advertised || supported.empty()) return false;
    const auto planned = config::scale_screen(display_.planned(viewport), supported.front(), advertised->primary);
    const auto& running = advertised->screen;
    return planned.density != running.density || planned.real_density != running.real_density ||
           planned.pixel_aspect_ratio_e4.value_or(10000) != running.pixel_aspect_ratio_e4.value_or(10000) ||
           planned.width_margin.value_or(0) != running.width_margin.value_or(0) ||
           planned.height_margin.value_or(0) != running.height_margin.value_or(0);
}

LiveApply::SessionKey LiveApply::session_key() const {
    const auto generation = video_.phone_generation();
    return {generation, link_generation_ == generation ? link_count_ : 0U};
}

std::optional<config::ScreenExtent> LiveApply::selected_stream() const {
    const auto& selected = video_.selected_profile();
    if (!selected) return std::nullopt;
    return config::ScreenExtent{selected->width, selected->height};
}

std::optional<LiveApply::Insets> LiveApply::phone_on(config::ScreenExtent stream) const {
    const auto advertised = margins_.advertised();
    if (!advertised) return std::nullopt;
    if (phone_insets_ && phone_insets_->session == session_key()) {
        // Unknown (a link reset before its advertisement, or a request
        // without an answer), or confirmed on another stream: no evidence.
        if (!phone_insets_->confirmed || phone_insets_->stream != stream) return std::nullopt;
        return phone_insets_->confirmed;
    }
    // The screen the current link advertised, as the phone lays it out on `stream`.
    const config::ScreenInsets none{};
    const auto screen = config::scale_screen(advertised->screen, advertised->primary, stream);
    return Insets{screen.content_insets.value_or(none), screen.stable_content_insets.value_or(none)};
}

std::optional<config::ScreenExtent> LiveApply::compare_stream() const {
    if (auto stream = selected_stream()) return stream;
    // An engaged part settles only on evidence for a running stream.
    if (insets_engaged_) return std::nullopt;
    // Planning only (is there anything to send?): without a running stream,
    // the stream the phone's last report is for.
    if (phone_insets_ && phone_insets_->session == session_key()) {
        return phone_insets_->confirmed ? std::optional{phone_insets_->stream} : std::nullopt;
    }
    const auto advertised = margins_.advertised();
    return advertised ? std::optional{advertised->primary} : std::nullopt;
}

bool LiveApply::phone_has(const Insets& reference) const {
    const auto stream = compare_stream();
    if (!stream) return false;
    const auto phone = phone_on(*stream);
    return phone && *phone == scaled(reference, *stream);
}

std::optional<LiveApply::Insets> LiveApply::reference_insets(std::optional<Viewport> viewport) const {
    if (margins_.supported().empty()) return std::nullopt;
    const auto planned = display_.planned(viewport);
    return Insets{planned.content_insets.value_or(config::ScreenInsets{}),
                  planned.stable_content_insets.value_or(config::ScreenInsets{})};
}

LiveApply::Insets LiveApply::scaled(const Insets& reference, config::ScreenExtent to) const {
    config::Screen screen;
    screen.content_insets = reference.content;
    screen.stable_content_insets = reference.stable;
    const auto out = config::scale_screen(screen, margins_.supported().front(), to);
    return Insets{out.content_insets.value_or(config::ScreenInsets{}),
                  out.stable_content_insets.value_or(config::ScreenInsets{})};
}

void LiveApply::begin_batch() {
    if (batch_) return;
    batch_ = true;
    batch_cancelled_ = false;
    insets_engaged_ = false;
    insets_failure_.reset();
    for (auto* axis : {&insets_, &path_, &restart_}) {
        if (axis->state != State::in_progress) *axis = Axis{};
    }
}

bool LiveApply::restart_reached_new_session() const {
    if (video_.phone_generation() != restart_generation_ && video_.selected_profile()) return true;
    return restart_without_phone_ && runtime_session() != restart_runtime_session_;
}

void LiveApply::start_restart(Clock::time_point now) {
    restart_follow_ups_ = 0;
    if (!video_.profile_offerable()) {
        restart_ = {State::failed, "profile_unavailable"};
        return;
    }
    restart_generation_ = video_.phone_generation();
    restart_without_phone_ = !video_.phone_active();
    restart_runtime_session_ = runtime_session();
    restart_again_ = false;
    if (!ports_.restart || !ports_.restart()) {
        restart_ = {State::failed, "restart_unavailable"};
        return;
    }
    restart_ = {State::in_progress, {}};
    restart_deadline_ = now + kRestartTimeout;
    // The new session advertises the planned insets, so a request that was
    // waiting, in flight or failed is replaced by the restart, not cancelled
    // (cancelled means a projection stop; review of #356 round 4).
    // The restart owns the phone from here: the new session advertises the
    // saved insets, so the insets part leaves the batch (no `insets` key) and
    // what the old session confirmed says nothing about the new one (review
    // of #356 rounds 7 and 8).
    insets_in_flight_.reset();
    insets_desired_.reset();
    insets_engaged_ = false;
    insets_failure_.reset();
    phone_insets_.reset();
    link_wait_.reset();
    derive_insets();  // no insets part: the new session advertises the saved insets
}

void LiveApply::fail_insets(std::string_view reason) {
    insets_failure_ = std::string{reason};
    insets_engaged_ = true;
    insets_in_flight_.reset();
    insets_desired_.reset();
    link_wait_.reset();
}

void LiveApply::derive_insets() {
    if (!batch_) return;  // the last batch's status stays as it settled
    // One comparison (#367 round 8): the latest target scaled to the running
    // stream against what the phone last reported for that stream. Pending
    // while a send or the new link's advertisement is awaited; an engaged
    // part never disappears (reconcile_insets() sends it again or fails it).
    const bool matches = insets_target_ && video_.phone_generation() == insets_generation_ &&
                         phone_has(*insets_target_);
    if (link_wait_ || insets_desired_) {
        insets_ = {State::in_progress, {}};
    } else if (insets_engaged_ && matches) {
        insets_ = {State::applied, {}};
    } else if (insets_failure_) {
        insets_ = {State::failed, *insets_failure_};
    } else {
        insets_ = insets_engaged_ ? Axis{State::in_progress, {}} : Axis{};
    }
}

void LiveApply::plan_insets(std::optional<Viewport> viewport, Clock::time_point now) {
    const auto reference = reference_insets(viewport);
    if (!reference) return;
    // The same target as the relink wait joins it: no deadline or state
    // changes (#367 round 4). Only a different target supersedes it. (Behind
    // a request in flight, the same target still queues one re-check after
    // the answer, which catches a stream change: review of #356.)
    if (link_wait_ && insets_target_ == *reference) return;
    insets_target_ = *reference;  // the open batch settles against the latest plan
    if (insets_generation_ != video_.phone_generation()) {
        insets_generation_ = video_.phone_generation();
        insets_failure_.reset();  // a failure of another session's part
    }
    if (!insets_in_flight_ && !insets_desired_ && phone_has(*reference)) {
        update_discovery(*reference);  // a later link still advertises the plan (#367)
        reconcile_insets(now);
        return;
    }
    link_wait_.reset();  // this plan replaces what the new link may have
    // A new attempt supersedes the previous attempt's failure (#367 round 9);
    // a failure of this attempt is recorded from here on.
    insets_failure_.reset();
    // The latest call's target, even when it equals what the phone had
    // before (a revert behind a request in flight).
    insets_desired_ = Desired{*reference, session_key(), next_desired_seq_++, now + kStreamWaitTimeout};
    reconcile_insets(now);
}

void LiveApply::reconcile_insets(Clock::time_point now, bool dispatch) {
    const auto key = session_key();
    const auto carries_desired = [&] {
        return insets_desired_ && insets_in_flight_ && insets_desired_->seq == insets_in_flight_->seq;
    };
    if (insets_in_flight_) {
        if (!video_.phone_active() || insets_in_flight_->session != key) {
            // Its session or link is gone, so its answer can never come.
            if (carries_desired()) fail_insets("insets_not_acknowledged");
            insets_in_flight_.reset();
        } else if (now >= insets_in_flight_->deadline) {
            // No answer: the phone may or may not lay them out now.
            phone_insets_ = PhoneInsets{insets_in_flight_->session, std::nullopt, {}};
            if (carries_desired()) fail_insets("insets_not_acknowledged");
            insets_in_flight_.reset();
        }
    }
    if (link_wait_) {
        if (!video_.phone_active() || video_.phone_generation() != link_wait_->session.generation ||
            now >= link_wait_->deadline) {
            // The phone session that would advertise is gone, or the new link
            // never advertised (and ran a stream) in time.
            fail_insets("link_reset");
        } else if (link_wait_->advertised && selected_stream()) {
            // The new link's advertisement is evidence once a stream runs.
            link_wait_.reset();
            if (!phone_has(*insets_target_)) insets_failure_ = "link_reset";
        }
    }
    if (insets_desired_ && (!video_.phone_active() || !margins_.advertised() || insets_desired_->session != key)) {
        fail_insets("insets_send_failed");  // planned for a session or link that is gone
    }
    const bool settled_part = batch_ && insets_engaged_ && !link_wait_ && !insets_desired_ && !insets_in_flight_;
    if (settled_part && !insets_failure_ &&
        (!video_.phone_active() || video_.phone_generation() != insets_generation_)) {
        fail_insets("link_reset");  // its phone session ended or was replaced
    }
    if (settled_part && insets_target_ && video_.phone_generation() == insets_generation_) {
        if (phone_has(*insets_target_)) {
            insets_failure_.reset();  // the phone lays out the latest target
        } else if (!insets_failure_) {
            // A stream change (or a stopped stream) left no evidence for the
            // running one: the target is due again, with its own deadline.
            insets_desired_ = Desired{*insets_target_, key, next_desired_seq_++, now + kStreamWaitTimeout};
        }
    }
    if (insets_desired_ && !insets_in_flight_ && dispatch) {  // else its answer comes first
        if (phone_has(insets_desired_->reference)) {
            update_discovery(insets_desired_->reference);  // nothing to send
            insets_desired_.reset();
        } else if (const auto stream = selected_stream()) {
            send_desired(*stream, now);
        } else if (now >= insets_desired_->stream_deadline) {
            fail_insets("insets_send_failed");  // no stream in time
        }
    }
    derive_insets();
}

void LiveApply::send_desired(config::ScreenExtent stream, Clock::time_point now) {
    const auto target = scaled(insets_desired_->reference, stream);
    // Checked on the running stream as the phone will lay them out: inside its
    // stream margins and the content margins it currently has. The session
    // checks again right before it sends (the stream may change meanwhile).
    if (!margins_.live_insets_problem(stream, target.content, target.stable).empty()) {
        fail_insets("insets_invalid");
        return;
    }
    const auto key = session_key();
    // A later link inside the session advertises them (#361), in the pixels
    // of the primary the session advertised.
    const auto discovery = scaled(insets_desired_->reference, margins_.advertised()->primary);
    const config::LiveInsetsRequest request{next_insets_id_++, stream, target.content, target.stable, key.link,
                                            discovery.content, discovery.stable};
    if (!ports_.send_insets || !ports_.send_insets(request)) {
        // Never left the supervisor: the phone's layout is unchanged.
        fail_insets("insets_send_failed");
        return;
    }
    insets_engaged_ = true;
    last_sent_ = Sent{discovery, key.generation};
    discovery_owed_.reset();  // this request carries the latest discovery insets
    insets_in_flight_ = InFlight{request.id, target, stream, key, insets_desired_->seq, now + kInsetsTimeout};
}

LiveApply::Reply LiveApply::apply(std::optional<Viewport> viewport, bool projecting, Clock::time_point now) {
    // Nothing runs: every saved value is read at the next start.
    // Work left by an ended session settles first, as its own batch. A
    // waiting target is not sent here: this call plans the newer one.
    reconcile_insets(now, /*dispatch=*/false);
    finish_if_done();
    if (!projecting || video_.projection_path().empty()) return Reply::next_session;
    // A call that starts nothing leaves the last batch's status as it was.
    const std::optional<std::array<Axis, 3>> before =
        batch_ ? std::nullopt : std::optional{std::array<Axis, 3>{insets_, path_, restart_}};
    begin_batch();
    const auto start_path_attempt = [&] {
        video_.switch_path_now();
        path_attempt_ = video_.path_attempt();
        path_timed_out_ = false;
        path_ = {State::in_progress, {}};
        path_deadline_ = now + kPathTimeout;
    };
    const auto& requested = video_.requested_path();
    // Every path switches live, nvdec_cpu after gpu_zero_copy too (#354).
    if (requested != video_.projection_path()) {
        if (!video_.effective_path().empty() && video_.effective_path() == video_.route(requested)) {
            // automatic already runs the requested route (or the reverse):
            // nothing reopens, and the display would not report it again.
            video_.switch_path_now(/*keep_effective=*/true);
            path_ = {State::applied, {}};
        } else {
            start_path_attempt();
        }
    } else {
        // The saved path is the running one again: nothing waits any more.
        if (path_.state == State::deferred) path_ = Axis{};
        if (path_.state != State::in_progress && video_.effective_path().empty() &&
            (!video_.path_cause().empty() || path_timed_out_)) {
            // The saved path failed in this projection (the display reported
            // why, or never reported): try it again as a new attempt.
            start_path_attempt();
        } else if (path_.state != State::in_progress && !video_.effective_path().empty() &&
                   !video_.path_overridden() && video_.route(requested) != video_.planned_route()) {
            // `automatic` resolves differently now: chosen again after a
            // fallback, or the display's support report changed.
            start_path_attempt();
        } else if (path_.state != State::in_progress && !video_.effective_path().empty() &&
                   !video_.path_overridden() && video_.offer_plan_stale()) {
            // nvdec_cpu keeps running; only its offer changes, with the
            // session restart needs_restart() asks for below.
            video_.switch_path_now(/*keep_effective=*/true);
        }
    }
    bool waits_for_session = false;
    if (restart_.state == State::in_progress) {
        // A session that started after the restart request missed this call's
        // values: one follow-up restart re-checks them when it is done.
        if (video_.phone_generation() != restart_generation_ ||
            (restart_without_phone_ && runtime_session() != restart_runtime_session_)) {
            restart_again_ = true;
        }
    } else if (!video_.phone_active()) {
        // A transport run that already read its runtime settings (the
        // wireless run waiting for a phone, or between reconnects) would give
        // the next phone stale values: restart the run now (review of #364).
        if (runtime_pending()) {
            start_restart(now);
        } else {
            waits_for_session = true;
        }
    } else if (needs_restart(viewport)) {
        start_restart(now);
    } else if (!margins_.advertised()) {
        // The phone session has not advertised its screen yet: discovery
        // reads the saved description.
        waits_for_session = true;
    } else {
        plan_insets(viewport, now);
    }
    const auto any = [&](State state) { return insets_.state == state || path_.state == state || restart_.state == state; };
    const bool live = any(State::in_progress) || any(State::failed) || any(State::applied);
    if (!live && !any(State::deferred)) {
        if (before) {
            // Nothing was started: no batch, no signal.
            batch_ = false;
            std::tie(insets_, path_, restart_) = std::tuple{(*before)[0], (*before)[1], (*before)[2]};
            return waits_for_session ? Reply::next_session : Reply::nothing_to_apply;
        }
        // This call settled the batch an earlier call opened (its pending
        // work is no longer needed): it ends now, with its signal.
        replied_applying_ = true;
        finish_if_done();
        return Reply::applying;
    }
    // A batch answered with applying always ends with one event, even when
    // a later call leaves only a deferral (review of #356 round 8, P3-2).
    if (live) replied_applying_ = true;
    finish_if_done();
    return live ? Reply::applying : Reply::next_session;
}

void LiveApply::insets_result(std::uint32_t id, bool applied, Clock::time_point now) {
    if (insets_in_flight_ && insets_in_flight_->id == id && insets_in_flight_->session == session_key()) {
        const auto answered = *std::exchange(insets_in_flight_, std::nullopt);
        // A refusal or a lost echo leaves the phone's layout unknown.
        phone_insets_ = PhoneInsets{answered.session,
                                    applied ? std::optional{answered.target} : std::nullopt, answered.stream};
        if (insets_desired_ && insets_desired_->seq == answered.seq) {
            // The answer for the latest target settles the part.
            if (applied) {
                // Confirmed on the stream it was sent for. If the phone runs
                // another stream now, reconcile_insets() finds no evidence for
                // it and sends the target again there. The echo supersedes
                // any earlier attempt's failure.
                insets_desired_.reset();
                insets_failure_.reset();
            } else {
                fail_insets("insets_not_acknowledged");
            }
        }
    }
    // A newer target goes out now, whatever the older answer was. The batch
    // settles at the next tick(), after every queued answer was read (review
    // of #356 round 8).
    reconcile_insets(now);
}

const LiveApply::Launch& LiveApply::launch_insets() {
    // Taken before any link_advertised() replaced the advertised insets.
    const auto generation = video_.phone_generation();
    if (!launch_ || launch_->generation != generation) {
        const auto advertised = margins_.advertised();
        launch_ = Launch{generation, advertised ? advertised->screen.content_insets : std::nullopt,
                         advertised ? advertised->screen.stable_content_insets : std::nullopt};
    }
    return *launch_;
}

void LiveApply::update_discovery(const Insets& reference) {
    discovery_owed_ = Owed{reference, video_.phone_generation()};
    flush_discovery();
}

void LiveApply::flush_discovery() {
    // The worker keeps one request: never overwrite the one in flight.
    if (!discovery_owed_ || insets_in_flight_) return;
    const auto advertised = margins_.advertised();
    const auto generation = video_.phone_generation();
    if (!advertised || !ports_.send_insets || discovery_owed_->generation != generation) {
        discovery_owed_.reset();  // its session is gone
        return;
    }
    const auto discovery = scaled(discovery_owed_->reference, advertised->primary);
    const config::ScreenInsets none{};
    const auto& launch = launch_insets();
    const auto current = last_sent_ && last_sent_->generation == generation
                             ? last_sent_->discovery
                             : Insets{launch.content.value_or(none), launch.stable.value_or(none)};
    if (current == discovery) {
        discovery_owed_.reset();
        return;
    }
    config::LiveInsetsRequest request{};
    request.id = next_insets_id_++;
    request.link = session_key().link;
    request.discovery_content = discovery.content;
    request.discovery_stable = discovery.stable;
    request.discovery_only = true;
    if (!ports_.send_insets(request)) return;  // owed: the next tick tries again
    last_sent_ = Sent{discovery, generation};
    discovery_owed_.reset();
}

void LiveApply::link_reset(Clock::time_point now) {
    reconcile_insets(now, /*dispatch=*/false);  // a wait of an ended phone session fails first
    (void)launch_insets();
    const auto generation = video_.phone_generation();
    if (link_generation_ != generation) {
        link_generation_ = generation;
        link_count_ = 0;
    }
    ++link_count_;
    // Nothing is known about the new link until it advertises its screen.
    phone_insets_ = PhoneInsets{session_key(), std::nullopt, {}};
    // #361: the insets this open batch applies or applied wait for what the
    // new link advertises; nothing is sent again on it.
    if (batch_ && insets_target_ && (insets_.state == State::applied || insets_.state == State::in_progress)) {
        insets_in_flight_.reset();
        insets_desired_.reset();
        insets_engaged_ = true;
        // A reset while already waiting keeps the first deadline; the newest
        // link of the same phone session is the one that advertises.
        link_wait_ = LinkWait{link_wait_ ? link_wait_->deadline : now + kStreamWaitTimeout, session_key(), false};
    }
    reconcile_insets(now);
}

void LiveApply::link_advertised(std::optional<config::ScreenInsets> content,
                                std::optional<config::ScreenInsets> stable, Clock::time_point now) {
    reconcile_insets(now, /*dispatch=*/false);  // before another session's report could settle it
    (void)launch_insets();  // before the advertised screen changes
    // What the new link really advertised is what the phone lays out.
    margins_.readvertise_insets(content, stable);
    phone_insets_.reset();
    // The wait settles against it once a stream runs on the new link.
    if (link_wait_ && link_wait_->session == session_key()) link_wait_->advertised = true;
    reconcile_insets(now);
}

void LiveApply::tick(std::optional<Viewport> viewport, Clock::time_point now) {
    flush_discovery();
    // The path failed to open under a phone session that was offered 1080p60:
    // replace that session, with or without a batch. Retried until the
    // transport takes the request.
    if (video_.fell_back() && video_.automatic_offer_stale() &&
        fallback_generation_ != video_.phone_generation() && ports_.restart && ports_.restart()) {
        fallback_generation_ = video_.phone_generation();
        if (path_.state == State::in_progress) path_deadline_ = now + kPathTimeout;
    }
    if (!batch_) return;
    reconcile_insets(now);
    if (path_.state == State::in_progress) {
        const auto& planned = video_.planned_route();
        if (planned.empty() || video_.path_attempt() != path_attempt_) {
            // The projection ended, or another attempt replaced this one.
            path_.state = State::cancelled;
            batch_cancelled_ = true;
        } else if (!video_.effective_path().empty() && video_.effective_path() == planned) {
            path_ = {State::applied, {}};
        } else if (video_.effective_path().empty() && !video_.path_cause().empty()) {
            path_ = {State::failed, video_.path_cause()};
        } else if (now >= path_deadline_) {
            path_ = {State::failed, "path_not_reported"};
            path_timed_out_ = true;
        }
    }
    if (restart_.state == State::in_progress) {
        // Runtime settings (review of #364 round 2): a restart is applied only
        // when the running snapshot matches the saved values. A replacement
        // run or session that read values older than the latest change gets
        // a fresh restart at once, whether or not a phone has connected yet.
        if (runtime_session() != restart_runtime_session_ && runtime_pending()) {
            // Automatic follow-ups keep the batch's deadline and are capped
            // (review of #364 round 3): values that keep changing after each
            // snapshot end the batch instead of restarting forever. Only a
            // new ApplySettingsNow starts a fresh deadline.
            if (now >= restart_deadline_ || restart_follow_ups_ >= kMaxRestartFollowUps) {
                restart_ = {State::failed, "runtime_settings_pending"};
                restart_again_ = false;
            } else {
                // Still waits for a phone session if the first restart did.
                const bool phoneless = restart_without_phone_;
                const auto deadline = restart_deadline_;
                const auto follow_ups = restart_follow_ups_ + 1;
                start_restart(now);
                restart_without_phone_ = restart_without_phone_ && phoneless;
                restart_deadline_ = deadline;
                restart_follow_ups_ = follow_ups;
            }
        } else if (restart_reached_new_session()) {
            restart_.state = State::applied;
            if (restart_again_) {
                restart_again_ = false;
                if (needs_restart(viewport)) {
                    start_restart(now);
                } else if (video_.phone_active()) {
                    plan_insets(viewport, now);
                }
            }
        } else if (now >= restart_deadline_) {
            restart_ = {State::failed, "restart_timeout"};
            restart_again_ = false;
        }
    }
    finish_if_done();
}

void LiveApply::end_projection() {
    bool cancelled = false;
    for (auto* state : {&insets_.state, &path_.state, &restart_.state}) {
        if (*state == State::in_progress) {
            *state = State::cancelled;
            cancelled = true;
        }
    }
    restart_again_ = false;
    path_timed_out_ = false;
    phone_insets_.reset();
    link_wait_.reset();
    insets_in_flight_.reset();
    insets_desired_.reset();
    if (batch_ && cancelled) batch_cancelled_ = true;
    // A batch still open settles now, as cancelled when it was cut short.
    finish_if_done();
    batch_ = false;
    replied_applying_ = false;
}

void LiveApply::forget() {
    end_projection();
    insets_ = path_ = restart_ = Axis{};
    last_ = Outcome::none;
}

LiveApply::Diagnostic LiveApply::diagnostic_for(std::string_view outcome) noexcept {
    if (outcome == "applied") return {false, "settings_applied"};
    if (outcome == "partial") return {false, "settings_apply_partial"};
    if (outcome == "next_session") return {false, "settings_apply_deferred"};
    return {true, "settings_apply_failed"};
}

std::string_view LiveApply::outcome_name(Outcome outcome) noexcept {
    switch (outcome) {
    case Outcome::none: return "idle";
    case Outcome::applied: return "applied";
    case Outcome::partial: return "partial";
    case Outcome::next_session: return "next_session";
    case Outcome::failed: return "failed";
    case Outcome::cancelled: return "cancelled";
    }
    return "idle";
}

void LiveApply::finish_if_done() {
    if (!batch_ || insets_.state == State::in_progress || path_.state == State::in_progress ||
        restart_.state == State::in_progress) {
        return;
    }
    batch_ = false;
    const auto any = [&](State state) { return insets_.state == state || path_.state == state || restart_.state == state; };
    // `failed` is for real failures only; a #354 deferral is not one.
    last_ = batch_cancelled_          ? Outcome::cancelled
            : any(State::failed)      ? Outcome::failed
            : !any(State::deferred)   ? Outcome::applied
            : any(State::applied)     ? Outcome::partial
                                      : Outcome::next_session;
    // Nothing ran live when the only change waits for the next projection;
    // a batch a call answered with applying still gets its event.
    const bool replied = std::exchange(replied_applying_, false);
    if ((last_ != Outcome::next_session || replied) && ports_.finished) ports_.finished(outcome_name(last_));
}

std::string LiveApply::reason() const {
    for (const auto state : {State::failed, State::deferred}) {
        for (const auto* axis : {&insets_, &path_, &restart_}) {
            if (axis->state == state) return axis->reason;
        }
    }
    return {};
}

std::map<std::string, std::string> LiveApply::status() const {
    std::map<std::string, std::string> out{
        {"outcome", std::string{batch_ ? std::string_view{"applying"} : outcome_name(last_)}},
    };
    const auto put = [&](const char* key, State state, bool restart) {
        if (const auto name = state_name(state, restart); !name.empty()) out.emplace(key, std::string{name});
    };
    put("insets", insets_.state, false);
    put("path", path_.state, false);
    put("restart", restart_.state, true);
    if (path_.state == State::in_progress) out["path"] = "switching";
    if (restart_again_) out.emplace("restart.follow_up", "true");
    if (const auto why = reason(); !why.empty()) out.emplace("reason", why);
    return out;
}

} // namespace aa::ipc
