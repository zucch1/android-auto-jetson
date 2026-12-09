// SPDX-License-Identifier: GPL-3.0-or-later
#include <aa/ipc/LiveApply.hpp>

#include <aa/ipc/DisplaySettings.hpp>
#include <aa/ipc/VideoSettings.hpp>

namespace aa::ipc {

TakesEffect display_field_takes_effect(std::string_view field) noexcept {
    return field.starts_with("content_insets") || field.starts_with("stable_content_insets")
        ? TakesEffect::live : TakesEffect::reconnect;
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

std::optional<LiveApply::Insets> LiveApply::running_insets() const {
    const auto& selected = video_.selected_profile();
    const auto advertised = margins_.advertised();
    if (!selected || !advertised) return std::nullopt;
    if (confirmed_insets_ && confirmed_generation_ == video_.phone_generation()) return confirmed_insets_;
    const auto screen = config::scale_screen(advertised->screen, advertised->primary,
                                             {selected->width, selected->height});
    return Insets{screen.content_insets.value_or(config::ScreenInsets{}),
                  screen.stable_content_insets.value_or(config::ScreenInsets{})};
}

std::optional<LiveApply::Insets> LiveApply::planned_insets(std::optional<Viewport> viewport) const {
    const auto& selected = video_.selected_profile();
    const auto& supported = margins_.supported();
    if (!selected || supported.empty()) return std::nullopt;
    const auto screen = config::scale_screen(display_.planned(viewport), supported.front(),
                                             {selected->width, selected->height});
    return Insets{screen.content_insets.value_or(config::ScreenInsets{}),
                  screen.stable_content_insets.value_or(config::ScreenInsets{})};
}

void LiveApply::begin_batch() {
    if (batch_) return;
    batch_ = true;
    batch_failed_ = false;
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
    if (insets_ == State::in_progress) insets_ = State::cancelled;
}

void LiveApply::send_insets(std::optional<Viewport> viewport, Clock::time_point now) {
    const auto target = planned_insets(viewport);
    const auto running = running_insets();
    if (!target || !running || *target == *running) return;
    if (insets_ == State::in_progress && insets_target_ == target) return;
    // Check the insets on the running stream as the phone will lay them out:
    // inside its stream margins and the content margins it currently has.
    const auto& selected = *video_.selected_profile();
    const auto advertised = margins_.advertised();
    auto screen = config::scale_screen(advertised->screen, advertised->primary, {selected.width, selected.height});
    if (const auto effective = margins_.status(now).effective;
        effective && effective->extent == config::ScreenExtent{selected.width, selected.height}) {
        screen.margins = effective->margins;
    }
    screen.content_insets = target->content;
    screen.stable_content_insets = target->stable;
    if (!config::invalid_screen_field(screen, selected.width, selected.height).empty()) {
        insets_ = State::failed;
        reason_ = "insets_invalid";
        return;
    }
    if (!ports_.send_insets || !ports_.send_insets(target->content, target->stable)) {
        insets_ = State::failed;
        reason_ = "insets_send_failed";
        return;
    }
    insets_ = State::in_progress;
    insets_target_ = target;
    insets_deadline_ = now + kInsetsTimeout;
}

LiveApply::Reply LiveApply::apply(std::optional<Viewport> viewport, bool projecting, Clock::time_point now) {
    // Nothing runs: every saved value is read at the next start.
    if (!projecting || video_.projection_path().empty()) return Reply::next_session;
    begin_batch();
    bool deferred = false;
    if (video_.requested_path() != video_.projection_path()) {
        if (video_.requested_path() == kCopyVideo && video_.zero_copy_reported()) {
            // #354: nvdec_cpu after gpu_zero_copy in one display process gave
            // decode_failed. Never switched live; the saved path waits.
            path_ = State::deferred;
            reason_ = "path_switch_unsupported";
            deferred = true;
        } else {
            video_.switch_path_now();
            path_ = State::in_progress;
            path_deadline_ = now + kPathTimeout;
        }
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
    } else {
        send_insets(viewport, now);
    }
    const bool in_progress = insets_ == State::in_progress || path_ == State::in_progress ||
                             restart_ == State::in_progress;
    const bool failed = insets_ == State::failed || path_ == State::failed || restart_ == State::failed;
    if (failed || deferred) batch_failed_ = true;
    if (!in_progress && !failed && !deferred && !batch_failed_) {
        // Nothing was started: no batch, no signal.
        batch_ = false;
    }
    finish_if_done();
    if (in_progress || failed) return Reply::applying;
    return deferred || waits_for_session ? Reply::next_session : Reply::nothing_to_apply;
}

void LiveApply::insets_result(bool applied) {
    if (insets_ != State::in_progress) return;
    if (applied) {
        insets_ = State::applied;
        confirmed_insets_ = insets_target_;
        confirmed_generation_ = video_.phone_generation();
    } else {
        insets_ = State::failed;
        reason_ = "insets_not_acknowledged";
        batch_failed_ = true;
    }
    finish_if_done();
}

void LiveApply::tick(std::optional<Viewport> viewport, Clock::time_point now) {
    if (!batch_) return;
    if (insets_ == State::in_progress && now >= insets_deadline_) {
        insets_ = State::failed;
        reason_ = "insets_not_acknowledged";
        batch_failed_ = true;
    }
    if (path_ == State::in_progress) {
        const auto& planned = video_.projection_path();
        const std::string_view route = planned == kAutomaticVideo ? kSoftwareVideo : std::string_view{planned};
        if (planned.empty()) {
            path_ = State::cancelled;
        } else if (!video_.effective_path().empty() && video_.effective_path() == route) {
            path_ = State::applied;
        } else if (video_.effective_path().empty() && !video_.path_cause().empty()) {
            path_ = State::failed;
            reason_ = video_.path_cause();
            batch_failed_ = true;
        } else if (now >= path_deadline_) {
            path_ = State::failed;
            reason_ = "path_not_reported";
            batch_failed_ = true;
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
                if (restart_ == State::failed || insets_ == State::failed) batch_failed_ = true;
            }
        } else if (now >= restart_deadline_) {
            restart_ = State::failed;
            restart_again_ = false;
            reason_ = "restart_timeout";
            batch_failed_ = true;
        }
    }
    finish_if_done();
}

void LiveApply::end_projection() {
    for (auto* state : {&insets_, &path_, &restart_}) {
        if (*state == State::in_progress) *state = State::cancelled;
    }
    restart_again_ = false;
    confirmed_insets_.reset();
    batch_ = false;
}

void LiveApply::finish_if_done() {
    if (!batch_ || insets_ == State::in_progress || path_ == State::in_progress || restart_ == State::in_progress) {
        return;
    }
    batch_ = false;
    last_ok_ = !batch_failed_;
    ran_ = true;
    if (ports_.finished) ports_.finished(last_ok_);
}

std::map<std::string, std::string> LiveApply::status() const {
    std::map<std::string, std::string> out{
        {"outcome", batch_ ? "applying" : !ran_ ? "idle" : last_ok_ ? "applied" : "failed"},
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
