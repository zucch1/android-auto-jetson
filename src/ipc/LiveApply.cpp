// SPDX-License-Identifier: GPL-3.0-or-later
#include <aa/ipc/LiveApply.hpp>

#include <aa/ipc/DisplaySettings.hpp>
#include <aa/ipc/VideoSettings.hpp>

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

std::optional<config::ScreenExtent> LiveApply::selected_stream() const {
    const auto& selected = video_.selected_profile();
    if (!selected) return std::nullopt;
    return config::ScreenExtent{selected->width, selected->height};
}

std::optional<LiveApply::Insets> LiveApply::running_insets() const {
    const auto stream = selected_stream();
    const auto advertised = margins_.advertised();
    if (!stream || !advertised) return std::nullopt;
    if (confirmed_insets_ && confirmed_generation_ == video_.phone_generation() && confirmed_stream_ == *stream) {
        return confirmed_insets_;
    }
    const auto screen = config::scale_screen(advertised->screen, advertised->primary, *stream);
    return Insets{screen.content_insets.value_or(config::ScreenInsets{}),
                  screen.stable_content_insets.value_or(config::ScreenInsets{})};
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
    reason_.clear();
    if (insets_ != State::in_progress) insets_ = State::none;
    if (path_ != State::in_progress) path_ = State::none;
    if (restart_ != State::in_progress) restart_ = State::none;
}

void LiveApply::start_restart(Clock::time_point now) {
    if (!video_.profile_offerable()) {
        restart_ = State::failed;
        reason_ = "profile_unavailable";
        return;
    }
    restart_generation_ = video_.phone_generation();
    restart_again_ = false;
    if (!ports_.restart || !ports_.restart()) {
        restart_ = State::failed;
        reason_ = "restart_unavailable";
        return;
    }
    restart_ = State::in_progress;
    restart_deadline_ = now + kRestartTimeout;
    // The new session advertises the planned insets.
    insets_in_flight_.reset();
    insets_wanted_.reset();
    if (insets_ == State::in_progress) insets_ = State::cancelled;
}

void LiveApply::fail_insets(std::string_view reason) {
    insets_ = State::failed;
    reason_ = reason;
    insets_in_flight_.reset();
    insets_wanted_.reset();
}

void LiveApply::send_target(const Insets& target, config::ScreenExtent stream, Clock::time_point now) {
    // Checked on the running stream as the phone will lay them out: inside its
    // stream margins and the content margins it currently has. The session
    // checks again right before it sends (the stream may change meanwhile).
    if (!margins_.live_insets_problem(stream, target.content, target.stable).empty()) {
        fail_insets("insets_invalid");
        return;
    }
    const config::LiveInsetsRequest request{next_insets_id_++, stream, target.content, target.stable};
    if (!ports_.send_insets || !ports_.send_insets(request)) {
        fail_insets("insets_send_failed");
        return;
    }
    insets_ = State::in_progress;
    insets_in_flight_ = InFlight{request.id, target, stream};
    insets_deadline_ = now + kInsetsTimeout;
}

void LiveApply::dispatch_wanted(Clock::time_point now, const std::optional<InFlight>& settled) {
    const auto stream = selected_stream();
    if (!insets_wanted_ || !stream) return;
    const auto target = scaled(*std::exchange(insets_wanted_, std::nullopt), *stream);
    // Right after a confirmation: send again whenever the stream changed or
    // the target differs from what was confirmed (review of #356 P2-1).
    const bool same = settled ? settled->stream == *stream && settled->target == target
                              : running_insets() == std::optional{target};
    if (same) {
        insets_ = State::applied;
        return;
    }
    send_target(target, *stream, now);
}

void LiveApply::send_insets(std::optional<Viewport> viewport, Clock::time_point now) {
    const auto reference = reference_insets(viewport);
    if (!reference) return;
    if (insets_in_flight_) {
        // One request in flight: the latest target follows once it settles,
        // even when it equals what the phone had before (a revert).
        insets_wanted_ = reference;
        insets_ = State::in_progress;
        return;
    }
    const auto stream = selected_stream();
    if (!stream) {
        // The session advertised its screen but no stream runs yet (before
        // the phone starts video, or after it stopped it): send once one is
        // selected, if the planned insets differ from the advertised ones.
        const auto advertised = margins_.advertised();
        if (!advertised) return;
        const config::ScreenInsets none{};
        const Insets was{advertised->screen.content_insets.value_or(none),
                         advertised->screen.stable_content_insets.value_or(none)};
        if (scaled(*reference, advertised->primary) == was) return;
        insets_wanted_ = reference;
        insets_ = State::in_progress;
        insets_deadline_ = now + kStreamWaitTimeout;
        return;
    }
    const auto target = scaled(*reference, *stream);
    if (running_insets() == std::optional{target}) return;
    send_target(target, *stream, now);
}

LiveApply::Reply LiveApply::apply(std::optional<Viewport> viewport, bool projecting, Clock::time_point now) {
    // Nothing runs: every saved value is read at the next start.
    if (!projecting || video_.projection_path().empty()) return Reply::next_session;
    begin_batch();
    const auto route = [](std::string_view path) {
        return path == kAutomaticVideo ? kSoftwareVideo : path;
    };
    const auto start_path_attempt = [&] {
        video_.switch_path_now();
        path_attempt_ = video_.path_attempt();
        path_timed_out_ = false;
        path_ = State::in_progress;
        path_deadline_ = now + kPathTimeout;
    };
    const auto& requested = video_.requested_path();
    if (requested != video_.projection_path()) {
        if (requested == kCopyVideo && video_.zero_copy_reported()) {
            // #354: nvdec_cpu after gpu_zero_copy in one display process gave
            // decode_failed. Never switched live; the saved path waits.
            path_ = State::deferred;
            reason_ = "path_switch_unsupported";
        } else if (!video_.effective_path().empty() && video_.effective_path() == route(requested)) {
            // automatic and software run the same route: nothing reopens, and
            // the display would not report the same route again.
            video_.switch_path_now(/*keep_effective=*/true);
            path_ = State::applied;
        } else {
            start_path_attempt();
        }
    } else if (path_ != State::in_progress && video_.effective_path().empty() &&
               (!video_.path_cause().empty() || path_timed_out_)) {
        // The saved path failed in this projection (the display reported why,
        // or never reported): try it again as a new attempt.
        start_path_attempt();
    }
    bool waits_for_session = false;
    if (restart_ == State::in_progress) {
        // A session that started after the restart request missed this call's
        // values: one follow-up restart re-checks them when it is done.
        if (video_.phone_generation() != restart_generation_) restart_again_ = true;
    } else if (!video_.phone_active()) {
        waits_for_session = true;
    } else if (needs_restart(viewport)) {
        start_restart(now);
    } else if (!margins_.advertised()) {
        // The phone session has not advertised its screen yet: discovery
        // reads the saved description.
        waits_for_session = true;
    } else {
        send_insets(viewport, now);
    }
    const auto any = [&](State state) { return insets_ == state || path_ == state || restart_ == state; };
    const bool live = any(State::in_progress) || any(State::failed) || any(State::applied);
    if (!live && !any(State::deferred)) {
        // Nothing was started: no batch, no signal.
        batch_ = false;
        return waits_for_session ? Reply::next_session : Reply::nothing_to_apply;
    }
    finish_if_done();
    return live ? Reply::applying : Reply::next_session;
}

void LiveApply::insets_result(std::uint32_t id, bool applied, Clock::time_point now) {
    if (!insets_in_flight_ || insets_in_flight_->id != id) return;
    const auto settled = *insets_in_flight_;
    insets_in_flight_.reset();
    if (!applied) {
        fail_insets("insets_not_acknowledged");
        finish_if_done();
        return;
    }
    confirmed_insets_ = settled.target;
    confirmed_generation_ = video_.phone_generation();
    confirmed_stream_ = settled.stream;
    if (!insets_wanted_) {
        insets_ = State::applied;
    } else if (selected_stream()) {
        dispatch_wanted(now, settled);
    } else {
        // No stream right now: the waiting target goes out once one runs.
        insets_deadline_ = now + kStreamWaitTimeout;
    }
    finish_if_done();
}

void LiveApply::link_reset() {
    confirmed_insets_.reset();
    if (insets_in_flight_) {
        fail_insets("insets_not_acknowledged");
        finish_if_done();
    }
}

void LiveApply::tick(std::optional<Viewport> viewport, Clock::time_point now) {
    if (!batch_) return;
    if (insets_ == State::in_progress && insets_in_flight_ && now >= insets_deadline_) {
        fail_insets("insets_not_acknowledged");
    }
    if (insets_ == State::in_progress && !insets_in_flight_ && insets_wanted_) {
        if (selected_stream()) {
            dispatch_wanted(now, std::nullopt);
        } else if (now >= insets_deadline_) {
            fail_insets("insets_send_failed");  // no stream started in time
        }
    }
    if (path_ == State::in_progress) {
        const auto& planned = video_.projection_path();
        const std::string_view route = planned == kAutomaticVideo ? kSoftwareVideo : std::string_view{planned};
        if (planned.empty() || video_.path_attempt() != path_attempt_) {
            // The projection ended, or another attempt replaced this one.
            path_ = State::cancelled;
            batch_cancelled_ = true;
        } else if (!video_.effective_path().empty() && video_.effective_path() == route) {
            path_ = State::applied;
        } else if (video_.effective_path().empty() && !video_.path_cause().empty()) {
            path_ = State::failed;
            reason_ = video_.path_cause();
        } else if (now >= path_deadline_) {
            path_ = State::failed;
            path_timed_out_ = true;
            reason_ = "path_not_reported";
        }
    }
    if (restart_ == State::in_progress) {
        if (video_.phone_generation() != restart_generation_ && video_.selected_profile()) {
            restart_ = State::applied;
            confirmed_insets_.reset();
            if (restart_again_) {
                restart_again_ = false;
                if (needs_restart(viewport)) {
                    start_restart(now);
                } else {
                    send_insets(viewport, now);
                }
            }
        } else if (now >= restart_deadline_) {
            restart_ = State::failed;
            restart_again_ = false;
            reason_ = "restart_timeout";
        }
    }
    finish_if_done();
}

void LiveApply::end_projection() {
    bool cancelled = false;
    for (auto* state : {&insets_, &path_, &restart_}) {
        if (*state == State::in_progress) {
            *state = State::cancelled;
            cancelled = true;
        }
    }
    restart_again_ = false;
    path_timed_out_ = false;
    confirmed_insets_.reset();
    insets_in_flight_.reset();
    insets_wanted_.reset();
    if (batch_ && cancelled) batch_cancelled_ = true;
    // A batch still open settles now, as cancelled when it was cut short.
    finish_if_done();
    batch_ = false;
}

void LiveApply::forget() {
    end_projection();
    insets_ = path_ = restart_ = State::none;
    reason_.clear();
    last_ = Outcome::none;
}

LiveApply::Diagnostic LiveApply::diagnostic_for(std::string_view outcome) noexcept {
    if (outcome == "applied") return {false, "settings_applied"};
    if (outcome == "partial") return {false, "settings_apply_partial"};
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
    if (!batch_ || insets_ == State::in_progress || path_ == State::in_progress || restart_ == State::in_progress) {
        return;
    }
    batch_ = false;
    const auto any = [&](State state) { return insets_ == state || path_ == state || restart_ == state; };
    // `failed` is for real failures only; a #354 deferral is not one.
    last_ = batch_cancelled_          ? Outcome::cancelled
            : any(State::failed)      ? Outcome::failed
            : !any(State::deferred)   ? Outcome::applied
            : any(State::applied)     ? Outcome::partial
                                      : Outcome::next_session;
    // Nothing ran live when the only change waits for the next projection.
    if (last_ != Outcome::next_session && ports_.finished) ports_.finished(outcome_name(last_));
}

std::map<std::string, std::string> LiveApply::status() const {
    std::map<std::string, std::string> out{
        {"outcome", std::string{batch_ ? std::string_view{"applying"} : outcome_name(last_)}},
    };
    const auto put = [&](const char* key, State state, bool restart) {
        if (const auto name = state_name(state, restart); !name.empty()) out.emplace(key, std::string{name});
    };
    put("insets", insets_, false);
    put("path", path_, false);
    put("restart", restart_, true);
    if (path_ == State::in_progress) out["path"] = "switching";
    if (restart_again_) out.emplace("restart.follow_up", "true");
    if (!reason_.empty()) out.emplace("reason", reason_);
    return out;
}

} // namespace aa::ipc
