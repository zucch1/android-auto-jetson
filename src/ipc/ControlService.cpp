// SPDX-License-Identifier: GPL-3.0-or-later
#include <aa/ipc/ControlService.hpp>
#include <aa/ipc/DayNightSettings.hpp>
#include <aa/ipc/DisplaySettings.hpp>
#include <aa/ipc/RuntimeSettings.hpp>
#include <aa/ipc/LiveApply.hpp>
#include <aa/ipc/VideoSettings.hpp>

#include <aa/ipc/Contract.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <sys/random.h>

namespace aa::ipc {

namespace {

constexpr std::uint16_t kMaxViewportDimension = 8192;
constexpr std::uint32_t kMaxViewportDpi = 2000;

} // namespace

core::Result<ControlService::Registered> ControlService::require_consumer(core::PhoneId skip_phone) {
    refresh_consumer_owner(skip_phone);
    if (!registered_.has_value()) {
        return Error{ErrorCode::ipc_consumer_rejected};
    }
    return *registered_;
}

void ControlService::teardown(std::string_view reason, DiagnosticSeverity severity) {
    selection_.reset();
    const auto consumer = registered_->consumer;
    if (confirmation_ != nullptr) {
        confirmation_->teardown(consumer);
    }
    if (projection_ == ProjectionState::projecting) {
        // Unregister and owner loss end a started projection the same way
        // StopProjection does, standalone wired included (#240 review P3-4).
        if (stop_legacy_projection_) (void)stop_legacy_projection_();
        if (auto* video = video_policy()) video->end_projection();
        if (auto* apply = live_apply()) apply->end_projection();
        projection_ = ProjectionState::stopped;
        events_.emit(StateChanged{ProjectionState::stopped, consumer});
    }
    // The next consumer starts with no apply outcome (review of #356).
    if (auto* apply = live_apply()) apply->forget();
    if (auto* video = video_policy()) video->end_registration();
    for (const auto request : gate_.close_all()) {
        phones_.pairing_cancelled(request);
        events_.emit(PairingClosed{request});
        if (!saving_ || saving_->request != request) finalize_pairing_outcome(request, "cancelled");
    }
    phone_navigation_focus_.store(true);
    verified_paused_generation_ = 0;
    screen_generation_.store(grants_ ? 1 : 0);
    clear_location(true);
    if (audio_) audio_->registration_ended(now());
    if (grants_) {
        grants_->on_registration_ended(consumer, now());
        sync_managed_screen_generation();
    }
    registered_.reset();
    open_pairing_.reset();
    viewport_.reset();
    idr_recovery_requested_.store(false);
    forced_keyframe_requested_.store(false);
    events_.emit(StateChanged{ProjectionState::stopped, core::ConsumerId{}});
    events_.emit(DiagnosticEmitted{severity, reason, consumer.value});
}

std::chrono::steady_clock::time_point ControlService::now() const {
    return clock_ ? clock_() : std::chrono::steady_clock::now();
}

void ControlService::refresh_consumer_owner(core::PhoneId skip_phone) {
    poll_approval();
    completed_revocations_.clear();
    if (grants_) {
        grants_->poll_deadlines(now());
    }
    // Reconcile first: a success resolves bond legs, so those records never reach the retry loop.
    if (confirmation_ != nullptr && confirmation_->reconciles() && now() >= next_reconcile_) reconcile_bonds();
    if (!revocations_.empty() && confirmation_ != nullptr) {
        const auto started = now();
        const auto deadline = started + kSourceRetirementTimeBudget;
        std::size_t index = source_retry_cursor_ % revocations_.size();
        std::size_t remaining = revocations_.size();
        std::size_t attempts = 0;
        while (remaining > 0 && !revocations_.empty() &&
               attempts < kSourceRetirementAttemptBudget &&
               (attempts == 0 || now() < deadline)) {
            index %= revocations_.size();
            auto& record = revocations_[index];
            const auto attempt_now = now();
            // The helper remembers only the last revoked phone: retry only the newest
            // pending AP revocation, and settle older ones once it completes (#371).
            const bool newer_ap_pending = record.ap_sequence &&
                record.progress.ap == helper::RevocationLeg::pending &&
                record.ap_sequence < latest_pending_ap_sequence();
            if ((skip_phone && record.snapshot.phone == skip_phone) ||
                newer_ap_pending ||
                (!record.progress.complete() && record.next_attempt > attempt_now)) {
                ++index;
                --remaining;
                continue;
            }
            ++attempts;
            const auto ap_seq = record.ap_sequence;
            const bool ap_was_pending = record.progress.ap == helper::RevocationLeg::pending;
            (void)attempt_revocation(record);
            const bool ap_completed = ap_was_pending &&
                record.progress.ap == helper::RevocationLeg::complete;
            if (record.progress.complete()) {
                record_completed_revocation(record);
                revocations_.erase(revocations_.begin() + static_cast<std::ptrdiff_t>(index));
                --remaining;
            } else {
                if (record.failures < 16) ++record.failures;
                if (record.failures >= 2) {
                    const auto shift = std::min<std::uint32_t>(record.failures - 2, 5);
                    const auto delay = std::chrono::seconds{1U << shift};
                    record.next_attempt = now() + std::min(delay, std::chrono::seconds{30});
                } else {
                    record.next_attempt = now();
                }
                ++index;
                --remaining;
            }
            if (ap_completed && ap_seq) {
                settle_older_ap_revocations(ap_seq);
                if (!revocations_.empty()) index %= revocations_.size();
                remaining = std::min(remaining, revocations_.size());
            }
        }
        source_retry_cursor_ = revocations_.empty() ? 0 : (index % revocations_.size());
    }
    if (!registered_.has_value()) {
        return;
    }
    if (open_pairing_ && now() >= open_pairing_->deadline) {
        phones_.pairing_cancelled(open_pairing_->request);
        events_.emit(DiagnosticEmitted{DiagnosticSeverity::warning, "pairing_expired", open_pairing_->request.value});
        const auto request = open_pairing_->request;
        const auto peer = open_pairing_->peer;
        open_pairing_.reset();
        retire_failed_pairing(registered_->consumer, request, peer);
        (void)gate_.cancel({registered_->consumer, registered_->name}, request);
        events_.emit(PairingClosed{request});
        finalize_pairing_outcome(request, "expired");
    }
    const auto owner = credentials_.name_owner(registered_->name);
    if (!owner.has_value() || !(owner.value() == registered_->connection)) {
        teardown("consumer_owner_lost", DiagnosticSeverity::warning);
    }
    if (registered_) report_failed_saves();
    if (registered_) {
        advance_enrolment();
        if (!registered_) return;
        for (const auto request : phones_.reap_expired()) {
            const auto peer = phones_.take_expired_wireless_identity(request);
            retire_failed_pairing(registered_->consumer, request, peer);
            (void)gate_.cancel({registered_->consumer, registered_->name}, request);
            if (open_pairing_ && open_pairing_->request == request) open_pairing_.reset();
            events_.emit(PairingClosed{request});
            finalize_pairing_outcome(request, "expired");
            events_.emit(DiagnosticEmitted{DiagnosticSeverity::warning, "pairing_expired", request.value});
        }
    }
}

core::Result<void> ControlService::admit(const BusName& caller, const Registered& active) {
    const auto uid = credentials_.unix_uid(caller);
    if (!uid.has_value()) {
        if (uid.error().code() != ErrorCode::ipc_peer_unauthorized) {
            events_.emit(DiagnosticEmitted{DiagnosticSeverity::warning, "peer_lookup_failed", 0});
            return uid.error();
        }
        events_.emit(DiagnosticEmitted{DiagnosticSeverity::warning, "access_denied", 0});
        return Error{ErrorCode::ipc_peer_unauthorized};
    }
    const auto owner = credentials_.name_owner(active.name);
    if (!owner.has_value()) {
        teardown("consumer_owner_lost", DiagnosticSeverity::warning);
        if (owner.error().code() != ErrorCode::ipc_peer_unauthorized) {
            return owner.error();
        }
        return Error{ErrorCode::ipc_peer_unauthorized};
    }
    if (!(owner.value() == active.connection)) {
        teardown("consumer_owner_lost", DiagnosticSeverity::warning);
        return Error{ErrorCode::ipc_peer_unauthorized};
    }
    const bool owns_name = owner.value() == caller;
    const ConsumerIdentity caller_identity{
        owns_name && caller == active.connection ? active.consumer : core::ConsumerId{},
        uid.value()};
    const ConsumerIdentity active_identity{active.consumer, config_.session_unix_uid};
    const auto decision = aa::ipc::authorize({caller_identity, active_identity, owns_name});
    if (decision != Authorization::allowed) {
        events_.emit(DiagnosticEmitted{DiagnosticSeverity::warning, "access_denied", 0});
        return Error{ErrorCode::ipc_peer_unauthorized};
    }
    return {};
}

core::Result<core::ConsumerId> ControlService::register_consumer(const BusName& caller,
                                                                 const BusName& consumer_name) {
    const auto uid = credentials_.unix_uid(caller);
    if (!uid.has_value()) {
        if (uid.error().code() != ErrorCode::ipc_peer_unauthorized) {
            events_.emit(DiagnosticEmitted{DiagnosticSeverity::warning, "peer_lookup_failed", 0});
            return uid.error();
        }
        events_.emit(DiagnosticEmitted{DiagnosticSeverity::warning, "access_denied", 0});
        return Error{ErrorCode::ipc_peer_unauthorized};
    }
    if (uid.value() != config_.session_unix_uid) {
        events_.emit(DiagnosticEmitted{DiagnosticSeverity::warning, "access_denied", 0});
        return Error{ErrorCode::ipc_peer_unauthorized};
    }
    const auto owner = credentials_.name_owner(consumer_name);
    if (!owner.has_value()) {
        if (owner.error().code() != ErrorCode::ipc_peer_unauthorized) {
            events_.emit(DiagnosticEmitted{DiagnosticSeverity::warning, "peer_lookup_failed", 0});
            return owner.error();
        }
        events_.emit(DiagnosticEmitted{DiagnosticSeverity::warning, "access_denied", 0});
        return Error{ErrorCode::ipc_peer_unauthorized};
    }
    if (!(owner.value() == caller)) {
        events_.emit(DiagnosticEmitted{DiagnosticSeverity::warning, "access_denied", 0});
        return Error{ErrorCode::ipc_peer_unauthorized};
    }
    if (config_.resource_mode.mode == ResourceMode::managed &&
        !config_.resource_mode.allowed_consumer_name.empty() &&
        consumer_name.value != config_.resource_mode.allowed_consumer_name) {
        events_.emit(DiagnosticEmitted{DiagnosticSeverity::warning, "access_denied", 0});
        return Error{ErrorCode::ipc_peer_unauthorized};
    }
    refresh_consumer_owner();
    if (registered_.has_value()) {
        events_.emit(DiagnosticEmitted{DiagnosticSeverity::warning, "consumer_rejected", 0});
        return Error{ErrorCode::ipc_consumer_rejected};
    }
    const core::ConsumerId consumer{next_consumer_id_++};
    registered_ = Registered{consumer, consumer_name, caller};
    events_.emit(StateChanged{ProjectionState::stopped, consumer});
    events_.emit(DiagnosticEmitted{DiagnosticSeverity::info, "consumer_registered", consumer.value});
    return consumer;
}

core::Result<void> ControlService::unregister_consumer(const BusName& caller) {
    const auto active = require_consumer();
    if (!active.has_value()) {
        return active.error();
    }
    const auto admitted = admit(caller, active.value());
    if (!admitted.has_value()) {
        return admitted.error();
    }
    teardown("consumer_unregistered", DiagnosticSeverity::info);
    return {};
}

namespace {

bool approved_for(const std::vector<std::map<std::string, std::string>>& rows,
                  ProjectionTransport transport, core::PhoneId phone) {
    const auto id = std::to_string(phone.value);
    const auto* name = transport == ProjectionTransport::wired ? "wired" : "wireless";
    return std::any_of(rows.begin(), rows.end(), [&](const auto& row) {
        return row.contains("phone_id") && row.at("phone_id") == id &&
               row.contains("transport") && row.at("transport") == name;
    });
}

} // namespace

core::Result<void> ControlService::start_session(const BusName& caller, std::uint64_t incarnation,
                                                 std::string_view transport, core::PhoneId phone) {
    const auto active = require_consumer();
    if (!active) return active.error();
    if (auto admitted = admit(caller, active.value()); !admitted) return admitted.error();
    if (!grants_) return Error{ErrorCode::session_illegal_transition};
    if (incarnation != grants_->incarnation()) return Error{ErrorCode::ipc_stale_incarnation};
    if (transport != "wired" && transport != "wireless") return Error{ErrorCode::ipc_malformed_request};
    const auto owner = active.value().consumer;
    if (!phone) {
        if (selection_) publish_projection_stop(owner);
        return {};
    }
    const auto kind = transport == "wired" ? ProjectionTransport::wired : ProjectionTransport::wireless;
    if (grants_->barrier_raised() ||
        (kind == ProjectionTransport::wireless &&
         (!grants_->permits_session(ResourceKind::wifi, owner) ||
          !grants_->permits_session(ResourceKind::bluetooth, owner)))) {
        return Error{ErrorCode::ipc_stale_state};
    }
    const auto approved = phones_.list_phones();
    if (!approved) return approved.error();
    if (!approved_for(approved.value(), kind, phone)) return Error{ErrorCode::ipc_malformed_request};

    if (selection_) publish_projection_stop(owner);
    selection_ = SessionSelection{kind, phone, ++selection_generation_};
    if (auto* video = video_policy()) video->begin_projection();
    projection_ = ProjectionState::projecting;
    events_.emit(StateChanged{projection_, owner});
    return {};
}

void ControlService::end_session(SessionSelection completed) {
    if (selection_ == completed) publish_projection_stop(registered_consumer());
}

void ControlService::resource_changed(const ResourceChangedEvent& event) {
    if (audio_) audio_->resource_changed(event);
    if (selection_ && selection_->transport == ProjectionTransport::wireless &&
        (event.resource == ResourceKind::wifi || event.resource == ResourceKind::bluetooth) &&
        (event.state == ResourceState::revoking || event.state == ResourceState::released ||
         event.state == ResourceState::unproven)) {
        publish_projection_stop(registered_consumer());
    }
    if (event.resource == ResourceKind::screen) {
        sync_managed_screen_generation();
    }
    events_.emit(event);
}

namespace {
// 0 on failure: there is deliberately no fallback to a predictable value.
std::uint64_t random_open_token() noexcept {
    std::uint64_t token = 0;
    while (token == 0) {
        const auto n = ::getrandom(&token, sizeof(token), 0);
        if (n < 0 && errno == EINTR) continue;
        if (n != static_cast<ssize_t>(sizeof(token))) return 0;
    }
    return token;
}
} // namespace

void ControlService::sync_managed_screen_generation() {
    if (!grants_) return;
    const bool open = screen_gate_open();
    auto generation = screen_generation();
    const bool currently_open = generation != 0 && (generation % 2 == 0);
    if (open != currently_open || generation == 0) {
        if (open) {
            // Reopening invalidates any earlier gate-close proof.
            verified_paused_generation_ = 0;
        } else {
            idr_recovery_requested_.store(false);
            forced_keyframe_requested_.store(false);
        }
        // Every effective open gets its own unguessable input token; every close
        // destroys it, so input bound before this open can never match (#441).
        screen_open_token_ = 0;
        if (open) {
            screen_open_token_ = screen_token_source_for_test_ ? screen_token_source_for_test_()
                                                               : random_open_token();
            if (screen_open_token_ == 0) {
                events_.emit(DiagnosticEmitted{DiagnosticSeverity::error,
                                               "screen_open_token_unavailable", 0});
            }
        }
        generation = generation == 0 ? (open ? 2 : 1) : (generation + 1);
        screen_generation_.store(generation);
    }
    // If retirement started while the gate was already proven closed at this
    // exact odd generation (e.g. SetScreenVisible(false) followed by detach or
    // revoke), satisfy the receiver half immediately without waiting for a
    // duplicate pause acknowledgement that will never be emitted.
    if (!open && (generation % 2 == 1) && verified_paused_generation_ == generation &&
        grants_->screen_retiring_attachment() != 0) {
        grants_->report_screen_receiver_retired(now());
    }
}

void ControlService::observe_phones(ProjectionTransport transport, std::vector<core::PhoneId> phones) {
    if (!grants_) return;
    auto& previous = attached_[transport];
    if (phones.empty() && previous.empty()) return;
    if (!phones.empty()) {
        const auto approved = phones_.list_phones();
        std::erase_if(phones, [&](auto phone) {
            return !phone || !approved || !approved_for(approved.value(), transport, phone);
        });
        std::sort(phones.begin(), phones.end());
        phones.erase(std::unique(phones.begin(), phones.end()), phones.end());
    }
    if (previous == phones) return;
    previous = std::move(phones);
    events_.emit(PhonesChanged{});
}

core::Result<std::vector<std::map<std::string, std::string>>> ControlService::list_attached_phones(
    const BusName& caller) {
    const auto active = require_consumer();
    if (!active) return active.error();
    if (auto admitted = admit(caller, active.value()); !admitted) return admitted.error();
    if (!grants_) return Error{ErrorCode::session_illegal_transition};
    std::vector<std::map<std::string, std::string>> result;
    for (const auto& [transport, phones] : attached_) {
        for (const auto phone : phones) {
            result.push_back({{"phone_id", std::to_string(phone.value)},
                              {"transport", transport == ProjectionTransport::wired ? "wired" : "wireless"}});
        }
    }
    return result;
}

core::Result<void> ControlService::start_projection(const BusName& caller) {
    const auto active = require_consumer();
    if (!active.has_value()) {
        return active.error();
    }
    const auto admitted = admit(caller, active.value());
    if (!admitted.has_value()) {
        return admitted.error();
    }
    if (grants_) {
        // Only StartSession may authorize a managed start.
        return Error{ErrorCode::session_illegal_transition};
    }
    if (projection_ == ProjectionState::projecting ||
        (projection_policy_ && (!projection_policy_->ready ||
                                (!projection_policy_->wired && !projection_policy_->wireless)))) {
        return Error{ErrorCode::session_illegal_transition};
    }
    if (projection_policy_ && projection_policy_->before_start_projection) {
        if (auto prepared = projection_policy_->before_start_projection(); !prepared) {
            events_.emit(DiagnosticEmitted{DiagnosticSeverity::error, "projection_start_failed",
                                           active.value().consumer.value});
            return prepared.error();
        }
    }
    if (auto* video = video_policy()) video->begin_projection();
    projection_ = ProjectionState::projecting;
    events_.emit(StateChanged{ProjectionState::projecting, active.value().consumer});
    events_.emit(DiagnosticEmitted{DiagnosticSeverity::info, "projection_started",
                                   active.value().consumer.value});
    return {};
}

core::Result<void> ControlService::stop_projection(const BusName& caller) {
    const auto active = require_consumer();
    if (!active.has_value()) {
        return active.error();
    }
    const auto admitted = admit(caller, active.value());
    if (!admitted.has_value()) {
        return admitted.error();
    }
    const bool stopped_legacy = stop_legacy_projection_ && stop_legacy_projection_();
    if (projection_ == ProjectionState::stopped && !stopped_legacy) {
        return Error{ErrorCode::session_illegal_transition};
    }
    publish_projection_stop(active.value().consumer);
    return {};
}

void ControlService::publish_projection_stop(core::ConsumerId consumer) {
    selection_.reset();
    if (audio_) audio_->end_session(0, now());
    if (grants_) {
        grants_->end_screen_session(now());
        sync_managed_screen_generation();
    }
    if (auto* video = video_policy()) video->end_projection();
    if (auto* apply = live_apply()) apply->end_projection();
    projection_ = ProjectionState::stopped;
    idr_recovery_requested_.store(false);
    forced_keyframe_requested_.store(false);
    events_.emit(StateChanged{ProjectionState::stopped, consumer});
    events_.emit(DiagnosticEmitted{DiagnosticSeverity::info, "projection_stopped", consumer.value});
}

core::Result<void> ControlService::set_projection_mode(const BusName& caller, std::string_view mode) {
    const auto active = require_consumer();
    if (!active) return active.error();
    if (auto admitted = admit(caller, active.value()); !admitted) return admitted.error();
    if (!projection_policy_) return Error{ErrorCode::session_illegal_transition};
    if (mode != "pairing_only" && mode != "projection_ready") {
        return Error{ErrorCode::invalid_argument};
    }
    const bool ready = mode == "projection_ready";
    if (ready && grants_) {
        // Managed mode (row 3) refuses legacy projection-ready so the
        // supervisor cannot start wired/wireless work outside the grant barrier.
        return Error{ErrorCode::session_illegal_transition};
    }
    if (ready && !projection_policy_->ready && projection_policy_->check_ready) {
        if (auto checked = projection_policy_->check_ready(); !checked) return checked.error();
    }
    projection_policy_->ready = ready;
    if (!ready && projection_ == ProjectionState::projecting) {
        publish_projection_stop(active.value().consumer);
    }
    return {};
}

core::Result<std::string> ControlService::set_content_margins(const BusName& caller,
                                                               config::ContentMargins::Geometry geometry) {
    const auto active = require_consumer();
    if (!active) return active.error();
    if (auto admitted = admit(caller, active.value()); !admitted) return admitted.error();
    if (!content_margins_) return Error{ErrorCode::session_illegal_transition};
    const auto result = content_margins_->set(geometry, now());
    if (!result) return result.error();
    return std::string{config::content_margins_outcome(result.value())};
}

core::Result<std::map<std::string, std::string>> ControlService::content_margins_status(const BusName& caller) {
    const auto active = require_consumer();
    if (!active) return active.error();
    if (auto admitted = admit(caller, active.value()); !admitted) return admitted.error();
    if (!content_margins_) return Error{ErrorCode::session_illegal_transition};
    const auto [outcome, effective, skipped, width_margin, height_margin, refused] = content_margins_->status(now());
    std::map<std::string, std::string> result{{"outcome", std::string{config::content_margins_outcome(outcome)}}};
    // 1.8.0: the last session start was refused, because even its fallback
    // screen left a pane below the floor. 1.6.0: the stored request was left
    // out of the last session start.
    if (refused) {
        result.emplace("reason", "offer_refused");
    } else if (skipped) {
        result.emplace("reason", "offer_unchecked");
    }
    if (effective) {
        const auto [extent, margins] = *effective;
        result.emplace("width", std::to_string(extent.width));
        result.emplace("height", std::to_string(extent.height));
        result.emplace("top", std::to_string(margins.top));
        result.emplace("bottom", std::to_string(margins.bottom));
        result.emplace("left", std::to_string(margins.left));
        result.emplace("right", std::to_string(margins.right));
        // 1.8.0: stream margins of the session's display description, at
        // this stream size. The phone leaves them outside its content.
        if (width_margin != 0) result.emplace("width_margin", std::to_string(width_margin));
        if (height_margin != 0) result.emplace("height_margin", std::to_string(height_margin));
    }
    return result;
}

core::Result<std::map<std::string, std::string>> ControlService::display_description(const BusName& caller) {
    const auto active = require_consumer();
    if (!active) return active.error();
    if (auto admitted = admit(caller, active.value()); !admitted) return admitted.error();
    auto* display = display_policy();
    if (!display) return Error{ErrorCode::session_illegal_transition};
    return display->status(viewport_);
}

core::Result<void> ControlService::set_display_description(const BusName& caller,
                                                           const std::map<std::string, std::string>& fields) {
    const auto active = require_consumer();
    if (!active) return active.error();
    if (auto admitted = admit(caller, active.value()); !admitted) return admitted.error();
    auto* display = display_policy();
    if (!display) return Error{ErrorCode::session_illegal_transition};
    return display->set(fields, viewport_);
}

void ControlService::clear_location(bool withdraw) {
    if (withdraw) location_.set_provider(false);
    else location_.clear();
    if (projection_policy_ && projection_policy_->clear_worker_location) {
        projection_policy_->clear_worker_location(withdraw);
    }
}

core::Result<void> ControlService::set_navigation_focus(const BusName& caller, std::string_view holder) {
    const auto active = require_consumer();
    if (!active) return active.error();
    if (auto admitted = admit(caller, active.value()); !admitted) return admitted.error();
    if (holder != "phone" && holder != "head_unit") return Error{ErrorCode::invalid_argument};
    phone_navigation_focus_.store(holder == "phone");
    return {};
}

void ControlService::report_navigation_request(std::optional<bool> requested) noexcept {
    // Single writer per active transport. Clearing an already idle link is a no-op.
    const auto sequence = navigation_request_.load();
    if (!requested && !(sequence & 3U)) return;
    const auto state = !requested ? 0U : (*requested ? 1U : 2U);
    navigation_request_.store(((sequence >> 2) + 1) * 4 + state);
}

core::Result<std::map<std::string, std::string>>
ControlService::navigation_focus_status(const BusName& caller) {
    const auto active = require_consumer();
    if (!active) return active.error();
    if (auto admitted = admit(caller, active.value()); !admitted) return admitted.error();
    const auto snapshot = navigation_request_.load();
    const auto state = snapshot & 3U;
    return std::map<std::string, std::string>{
        {"holder", phone_navigation_focus() ? "phone" : "head_unit"},
        {"phone_request", state == 1 ? "request" : state == 2 ? "release" : "none"},
        {"sequence", std::to_string(snapshot >> 2)}};
}

core::Result<void> ControlService::set_location_provider(const BusName& caller, bool enabled) {
    const auto active = require_consumer();
    if (!active) return active.error();
    if (auto admitted = admit(caller, active.value()); !admitted) return admitted.error();
    if (enabled) location_.set_provider(true);
    else clear_location(true);
    return {};
}

core::Result<void> ControlService::push_location(const BusName& caller,
                                                std::map<std::string, std::string> fields) {
    const auto active = require_consumer();
    if (!active) return active.error();
    if (auto admitted = admit(caller, active.value()); !admitted) return admitted.error();
    if (!location_.declared()) return Error{ErrorCode::session_illegal_transition};
    if (fields.empty()) {
        clear_location(false);
        return {};
    }
    const auto read = [&](const char* key, auto& value) {
        const auto node = fields.extract(key);
        if (!node) return false;
        const auto& text = node.mapped();
        const auto end = text.data() + text.size();
        const auto parsed = std::from_chars(text.data(), end, value);
        return parsed.ec == std::errc{} && parsed.ptr == end;
    };
    const auto optional = [&](const char* key, auto& field) {
        return !fields.contains(key) || read(key, field.emplace());
    };
    core::Location fix;
    if (!read("monotonic_ms", fix.monotonic_ms) || !read("latitude_e7", fix.latitude_e7) ||
        !read("longitude_e7", fix.longitude_e7) || !read("accuracy_mm", fix.accuracy_mm) ||
        !optional("speed_mm_s", fix.speed_mm_s) || !optional("bearing_e6", fix.bearing_e6) ||
        !optional("altitude_cm", fix.altitude_cm) || !fields.empty() || !location_.update(fix)) {
        return Error{ErrorCode::invalid_argument};
    }
    return {};
}

void ControlService::report_failed_saves() {
    // The setter already answered, so tell the consumer to re-read `save` (#392).
    auto* video = video_policy();
    auto* display = display_policy();
    auto* runtime = runtime_settings_policy();
    for (auto* writer : {video ? &video->writer() : nullptr, display ? &display->writer() : nullptr,
                         runtime ? runtime->writer() : nullptr, day_night_ ? day_night_->writer() : nullptr}) {
        if (writer && writer->take_failure()) {
            events_.emit(DiagnosticEmitted{DiagnosticSeverity::error, "settings_save_failed",
                                           registered_->consumer.value});
        }
    }
}

core::Result<void> ControlService::set_day_night(const BusName& caller, std::string_view mode) {
    const auto active = require_consumer();
    if (!active) return active.error();
    if (auto admitted = admit(caller, active.value()); !admitted) return admitted.error();
    if (!day_night_) return Error{ErrorCode::session_illegal_transition};
    return day_night_->set(mode);
}

core::Result<std::map<std::string, std::string>> ControlService::day_night_status(const BusName& caller) {
    const auto active = require_consumer();
    if (!active) return active.error();
    if (auto admitted = admit(caller, active.value()); !admitted) return admitted.error();
    if (!day_night_) return Error{ErrorCode::session_illegal_transition};
    return day_night_->status();
}

core::Result<std::vector<std::map<std::string, std::string>>> ControlService::runtime_settings(
    const BusName& caller) {
    const auto active = require_consumer();
    if (!active) return active.error();
    if (auto admitted = admit(caller, active.value()); !admitted) return admitted.error();
    const auto* runtime = runtime_settings_policy();
    if (!runtime) return Error{ErrorCode::session_illegal_transition};
    return runtime->rows();
}

core::Result<void> ControlService::set_runtime_setting(const BusName& caller, std::string_view name,
                                                       std::string_view value) {
    const auto active = require_consumer();
    if (!active) return active.error();
    if (auto admitted = admit(caller, active.value()); !admitted) return admitted.error();
    auto* runtime = runtime_settings_policy();
    if (!runtime) return Error{ErrorCode::session_illegal_transition};
    return runtime->set(name, value);
}

core::Result<void> ControlService::reset_runtime_setting(const BusName& caller, std::string_view name) {
    const auto active = require_consumer();
    if (!active) return active.error();
    if (auto admitted = admit(caller, active.value()); !admitted) return admitted.error();
    auto* runtime = runtime_settings_policy();
    if (!runtime) return Error{ErrorCode::session_illegal_transition};
    return runtime->reset(name);
}

core::Result<std::string> ControlService::apply_settings_now(const BusName& caller) {
    const auto active = require_consumer();
    if (!active) return active.error();
    if (auto admitted = admit(caller, active.value()); !admitted) return admitted.error();
    auto* apply = live_apply();
    if (!apply) return Error{ErrorCode::session_illegal_transition};
    const auto reply = apply->apply(viewport_, projection_ == ProjectionState::projecting, now());
    return std::string{LiveApply::to_string(reply)};
}

core::Result<std::map<std::string, std::string>> ControlService::apply_status(const BusName& caller) {
    const auto active = require_consumer();
    if (!active) return active.error();
    if (auto admitted = admit(caller, active.value()); !admitted) return admitted.error();
    const auto* apply = live_apply();
    if (!apply) return Error{ErrorCode::session_illegal_transition};
    return apply->status();
}

core::Result<void> ControlService::set_video_choice(const BusName& caller, bool path, std::string_view value) {
    const auto active = require_consumer();
    if (!active) return active.error();
    if (auto admitted = admit(caller, active.value()); !admitted) return admitted.error();
    auto* video = video_policy();
    if (!video) return Error{ErrorCode::session_illegal_transition};
    return path ? video->set_path(value) : video->set_profile(value);
}

core::Result<std::map<std::string, std::string>> ControlService::video_settings(const BusName& caller) {
    const auto active = require_consumer();
    if (!active) return active.error();
    if (auto admitted = admit(caller, active.value()); !admitted) return admitted.error();
    const auto* video = video_policy();
    if (!video) return Error{ErrorCode::session_illegal_transition};
    return video->status(viewport_, projection_ == ProjectionState::projecting);
}

core::Result<std::vector<std::map<std::string, std::string>>> ControlService::video_options(const BusName& caller) {
    const auto active = require_consumer();
    if (!active) return active.error();
    if (auto admitted = admit(caller, active.value()); !admitted) return admitted.error();
    const auto* video = video_policy();
    if (!video) return Error{ErrorCode::session_illegal_transition};
    return video->options(viewport_);
}

core::Result<void> ControlService::report_video_path(const BusName& caller, std::uint64_t projection,
        std::string_view effective, std::string_view cause, bool operator_override) {
    const auto active = require_consumer();
    if (!active) return active.error();
    if (auto admitted = admit(caller, active.value()); !admitted) return admitted.error();
    auto* video = video_policy();
    if (!video || projection_ != ProjectionState::projecting) return Error{ErrorCode::session_illegal_transition};
    return video->report_path(projection, effective, cause, operator_override);
}

core::Result<void> ControlService::report_video_support(const BusName& caller, std::string_view path,
                                                         std::string_view cause) {
    const auto active = require_consumer();
    if (!active) return active.error();
    if (auto admitted = admit(caller, active.value()); !admitted) return admitted.error();
    auto* video = video_policy();
    if (!video) return Error{ErrorCode::session_illegal_transition};
    return video->report_support(path, cause);
}

core::Result<void> ControlService::set_transport_enabled(const BusName& caller,
                                                         std::string_view transport, bool enabled) {
    const auto active = require_consumer();
    if (!active) return active.error();
    if (auto admitted = admit(caller, active.value()); !admitted) return admitted.error();
    if (!projection_policy_) return Error{ErrorCode::session_illegal_transition};
    ProjectionTransport changed;
    if (transport == "wired") {
        projection_policy_->wired = enabled;
        changed = ProjectionTransport::wired;
    } else if (transport == "wireless") {
        projection_policy_->wireless = enabled;
        changed = ProjectionTransport::wireless;
    } else {
        return Error{ErrorCode::invalid_argument};
    }
    if (!enabled && projection_ == ProjectionState::projecting &&
        (projection_policy_->active_transport == changed ||
         (!projection_policy_->wired && !projection_policy_->wireless))) {
        publish_projection_stop(active.value().consumer);
    }
    return {};
}

core::Result<void> ControlService::set_screen_visible(const BusName& caller, bool visible) {
    const auto active = require_consumer();
    if (!active) return active.error();
    if (auto admitted = admit(caller, active.value()); !admitted) return admitted.error();
    if (!config_.screen_gate) return Error{ErrorCode::session_illegal_transition};
    if (grants_) {
        grants_->set_screen_visible(visible);
        sync_managed_screen_generation();
        return {};
    }
    const auto generation = screen_generation();
    if (generation && visible == (generation % 2 == 0)) return {};
    if (!visible) {
        idr_recovery_requested_.store(false);
        forced_keyframe_requested_.store(false);
    }
    // Reserve 2 for an initial show. A coalesced first hide/show must
    // remain distinguishable from that no-op on an attached screen.
    screen_generation_.store(generation ? generation + 1 : (visible ? 2 : 3));
    return {};
}

core::Result<void> ControlService::request_idr_recovery(const BusName& caller) {
    const auto active = require_consumer();
    if (!active.has_value()) {
        return active.error();
    }
    const auto admitted = admit(caller, active.value());
    if (!admitted.has_value()) {
        return admitted.error();
    }
    if (projection_ != ProjectionState::projecting) {
        return Error{ErrorCode::session_illegal_transition};
    }
    if (screen_generation() % 2 || (session_active_ && !session_active_())) {
        return Error{ErrorCode::session_illegal_transition};
    }
    const auto* video = video_policy();
    if (auto* apply = live_apply(); (apply && apply->path_switch_waiting()) || (video && video->fallback_waiting())) {
        forced_keyframe_requested_.store(true);
    } else {
        idr_recovery_requested_.store(true);
    }
    events_.emit(DiagnosticEmitted{DiagnosticSeverity::info, "idr_recovery_requested",
                                   active.value().consumer.value});
    return {};
}

StateSnapshot ControlService::state() {
    refresh_consumer_owner();
    return StateSnapshot{projection_,
                         registered_.has_value() ? registered_->consumer : core::ConsumerId{}};
}

std::map<std::string, std::string> ControlService::capabilities() const {
    std::map<std::string, std::string> result{
        {"contract.interface", std::string{kContractInterface}},
        {"contract.semver", std::string{contract_semver()}},
        {"consumer.exclusive", "true"},
        {"pairing.one_time_request_ids", "true"},
        {"pairing.outcomes", "true"},
        {"phones.list", "true"},
        {"display.viewport", "true"},
        {"diagnostics.events", "true"},
    };
    if (projection_policy_) {
        result.emplace("projection.mode", "true");
        result.emplace("projection.mode.current", projection_policy_->ready ? "projection_ready" : "pairing_only");
        result.emplace("transport.control", "true");
        result.emplace("transport.wired.enabled", projection_policy_->wired ? "true" : "false");
        result.emplace("transport.wireless.enabled", projection_policy_->wireless ? "true" : "false");
    }
    if (video_policy()) result.emplace("video.settings", "true");
    if (const auto* display = display_policy()) {
        result.emplace("display.description", "true");
        result.emplace("display.description.experimental_geometry",
                       display->experimental_geometry() ? "true" : "false");
    }
    // 1.9.0: extended only (GetCapabilities stays at its 1.6.0 keys).
    if (day_night_) result.emplace("display.day_night", "true");
    // 1.10.0: extended only.
    if (live_apply()) result.emplace("settings.apply_now", "true");
    // 1.25.0: extended only.
    if (video_policy()) {
        result.emplace("video.support", "true");
        // 1.26.0: ReportVideoSupport takes nvdec_cpu too.
        result.emplace("video.support.nvdec_cpu", "true");
    }
    // 1.11.0: extended only.
    if (runtime_settings_policy()) result.emplace("settings.runtime", "true");
    // 1.12.0: extended only. Report the requested state, even before setup.
    if (config_.screen_gate) result.emplace("display.screen_visible", screen_generation() % 2 ? "false" : "true");
    // 1.13.0: capability only, independent of current sharing consent.
    result.emplace("sensor.location", "true");
    // 1.14.0: expose support only. Policy and phone intent are consumer-only.
    result.emplace("navigation.focus", "true");
    // Installation mode, grants and named session control (#269).
    result.emplace("resources.mode", std::string{to_string(config_.resource_mode.mode)});
    if (grants_) {
        result.emplace("resources.control", "true");
        result.emplace("resources.start_session", "true");
        result.emplace("resources.screen_gate", "true");
        result.emplace("resources.sleep", "true");
        result.emplace("resources.incarnation", std::to_string(grants_->incarnation()));
        result.emplace("resources.wifi", "true");
        result.emplace("resources.bluetooth", "true");
        result.emplace("resources.audio", "true");
        // 1.32.0: extended only. Matched exactly until the freeze.
        if (audio_) {
            result.emplace("audio.handoff.draft", "1");
            result.emplace("audio.handoff.video", "idle");
        }
        result.emplace("resources.screen", "true");
    }
    if (content_margins_) {
        result.emplace("display.live_margins", "true");
        if (wired_margins_next_session_) result.emplace("display.live_margins.wired", "next_session");
    }
    return result;
}

std::map<std::string, std::string> ControlService::legacy_capabilities() const {
    // Frozen at the 1.6.0 key set (16 keys). Never add to this list: new keys
    // belong only in capabilities(), read with GetExtendedCapabilities.
    static constexpr std::array<std::string_view, 16> kLegacyKeys{
        "contract.interface", "contract.semver", "consumer.exclusive",
        "pairing.one_time_request_ids", "pairing.outcomes", "phones.list",
        "display.viewport", "diagnostics.events", "projection.mode",
        "projection.mode.current", "transport.control", "transport.wired.enabled",
        "transport.wireless.enabled", "video.settings", "display.live_margins",
        "display.live_margins.wired",
    };
    auto all = capabilities();
    std::map<std::string, std::string> result;
    for (const auto key : kLegacyKeys) {
        if (auto entry = all.find(std::string{key}); entry != all.end()) {
            result.insert(all.extract(entry));
        }
    }
    return result;
}

core::Result<std::vector<std::map<std::string, std::string>>> ControlService::list_phones(
    const BusName& caller) {
    const auto active = require_consumer();
    if (!active.has_value()) {
        return active.error();
    }
    const auto admitted = admit(caller, active.value());
    if (!admitted.has_value()) {
        return admitted.error();
    }
    return phones_.list_phones();
}

core::Result<std::string> ControlService::pairing_outcome(const BusName& caller,
                                                          core::PairingRequestId request) {
    const auto active = require_consumer();
    if (!active.has_value()) {
        return active.error();
    }
    const auto admitted = admit(caller, active.value());
    if (!admitted.has_value()) {
        return admitted.error();
    }
    if (!request) {
        return Error{ErrorCode::ipc_malformed_request};
    }
    for (const auto& record : pairing_outcomes_) {
        if (record.request != request) {
            continue;
        }
        if (record.consumer != active.value().consumer) {
            return Error{ErrorCode::ipc_peer_unauthorized};
        }
        return record.outcome;
    }
    return Error{ErrorCode::ipc_malformed_request};
}

void ControlService::record_pairing_pending(core::PairingRequestId request,
                                            core::ConsumerId consumer) {
    if (pairing_outcomes_.size() >= PairingGate::kIssuedBudget) {
        pairing_outcomes_.erase(pairing_outcomes_.begin());
    }
    pairing_outcomes_.push_back(PairingOutcomeRecord{request, consumer, "pending", false});
}

void ControlService::finalize_pairing_outcome(core::PairingRequestId request,
                                              std::string_view outcome) {
    for (auto& record : pairing_outcomes_) {
        if (record.request != request) {
            continue;
        }
        if (record.terminal) {
            return;
        }
        record.outcome = std::string{outcome};
        record.terminal = true;
        events_.emit(PairingCompleted{request, record.outcome});
        return;
    }
}

std::uint64_t ControlService::ping() const noexcept {
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(now).count());
}

core::Result<void> ControlService::set_display_viewport(const BusName& caller, Viewport viewport) {
    const auto active = require_consumer();
    if (!active.has_value()) {
        return active.error();
    }
    const auto admitted = admit(caller, active.value());
    if (!admitted.has_value()) {
        return admitted.error();
    }
    if (viewport.width == 0 || viewport.width > kMaxViewportDimension ||
        viewport.height == 0 || viewport.height > kMaxViewportDimension ||
        viewport.dpi == 0 || viewport.dpi > kMaxViewportDpi) {
        return Error{ErrorCode::invalid_argument};
    }
    viewport_ = viewport;
    events_.emit(DiagnosticEmitted{DiagnosticSeverity::info, "viewport_set", 0});
    return {};
}

core::Result<std::map<std::string, std::string>> ControlService::get_resources(
    const BusName& caller) {
    const auto active = require_consumer();
    if (!active) return active.error();
    if (auto admitted = admit(caller, active.value()); !admitted) return admitted.error();
    if (!grants_) return Error{ErrorCode::session_illegal_transition};
    auto resources = grants_->get_resources(active.value().consumer, now(),
                                            transport_active());
    resources.insert_or_assign("screen.open_token", std::to_string(screen_open_token()));
    if (audio_) audio_->describe_resources(resources);
    return resources;
}

core::Result<std::uint64_t> ControlService::grant_resource(
    const BusName& caller, std::uint64_t incarnation, std::string_view resource,
    std::uint64_t want_id, std::uint64_t replaces,
    const std::map<std::string, std::string>& terms) {
    const auto active = require_consumer();
    if (!active) return active.error();
    if (auto admitted = admit(caller, active.value()); !admitted) return admitted.error();
    if (!grants_) return Error{ErrorCode::session_illegal_transition};
    if (audio_ && resource == "audio")
        return audio_->grant(active.value().consumer, incarnation, want_id, replaces, terms, now());
    return grants_->grant_resource(active.value().consumer, incarnation, resource, want_id,
                                   replaces, terms, now());
}

core::Result<void> ControlService::refuse_resource(
    const BusName& caller, std::uint64_t incarnation, std::string_view resource,
    std::uint64_t want_id, std::string_view reason) {
    const auto active = require_consumer();
    if (!active) return active.error();
    if (auto admitted = admit(caller, active.value()); !admitted) return admitted.error();
    if (!grants_) return Error{ErrorCode::session_illegal_transition};
    return grants_->refuse_resource(active.value().consumer, incarnation, resource, want_id,
                                    reason, now());
}

core::Result<std::map<std::string, std::string>> ControlService::revoke_resource(
    const BusName& caller, std::uint64_t incarnation, std::string_view resource,
    std::uint64_t number, std::uint32_t deadline_ms, std::string_view reason) {
    const auto active = require_consumer();
    if (!active) return active.error();
    if (auto admitted = admit(caller, active.value()); !admitted) return admitted.error();
    if (!grants_) return Error{ErrorCode::session_illegal_transition};
    return grants_->revoke_resource(active.value().consumer, incarnation, resource, number,
                                    deadline_ms, reason, now());
}

core::Result<std::map<std::string, std::string>> ControlService::get_grant(
    const BusName& caller, std::uint64_t incarnation, std::string_view resource,
    std::uint64_t number) {
    const auto active = require_consumer();
    if (!active) return active.error();
    if (auto admitted = admit(caller, active.value()); !admitted) return admitted.error();
    if (!grants_) return Error{ErrorCode::session_illegal_transition};
    if (!audio_ || resource != "audio")
        return grants_->get_grant(active.value().consumer, incarnation, resource, number, now());
    const auto owner = grants_->owner_of(ResourceKind::audio, number);
    auto status = grants_->get_grant(audio_->left_behind(number) && owner ? *owner : active.value().consumer,
                                     incarnation, resource, number, now());
    if (status) audio_->describe_grant(number, status.value(), now());
    return status;
}

void ControlService::bind_audio() {
    audio_->bind(*grants_, [this](AudioEvent event) {
        if (!registered_) return;
        std::visit([&](auto& signal) {
            signal.to = registered_->connection;
            signal.incarnation = grants_->incarnation();
            signal.registration = registered_->consumer;
            events_.emit(signal);
        }, event);
    }, [this] { return now(); });
}

core::Result<core::ConsumerId> ControlService::audio_caller(const BusName& caller) {
    const auto active = require_consumer();
    if (!active) return active.error();
    if (auto admitted = admit(caller, active.value()); !admitted) return admitted.error();
    if (!audio_) return Error{ErrorCode::session_illegal_transition};
    return active.value().consumer;
}

core::Result<AudioEndpoint> ControlService::open_audio(
    const BusName& caller, std::uint64_t incarnation, std::uint64_t grant, std::uint64_t session,
    std::uint32_t version, std::uint32_t max_payload) {
    const auto active = audio_caller(caller);
    if (!active) return active.error();
    return audio_->open(active.value(), incarnation, grant, session, version, max_payload, now());
}

core::Result<void> ControlService::confirm_audio_retired(
    const BusName& caller, std::uint64_t incarnation, std::uint64_t grant, std::uint64_t session,
    std::string_view proof) {
    const auto active = audio_caller(caller);
    if (!active) return active.error();
    return audio_->confirm_retired(active.value(), incarnation, grant, session, proof, now());
}

core::Result<void> ControlService::reply_audio_focus(
    const BusName& caller, std::uint64_t incarnation, std::uint64_t registration,
    std::uint64_t session, std::uint64_t grant, std::uint64_t request, std::uint32_t state) {
    const auto active = audio_caller(caller);
    if (!active) return active.error();
    return audio_->reply_focus(active.value(), incarnation, registration, session, grant, request, state);
}

core::Result<void> ControlService::set_audio_focus(
    const BusName& caller, std::uint64_t incarnation, std::uint64_t grant, std::uint64_t session,
    std::uint32_t state) {
    const auto active = audio_caller(caller);
    if (!active) return active.error();
    return audio_->set_focus(incarnation, grant, session, state);
}

core::Result<std::map<std::string, std::string>> ControlService::release_all(
    const BusName& caller, std::uint64_t incarnation, std::uint32_t deadline_ms,
    std::string_view reason) {
    const auto active = require_consumer();
    if (!active) return active.error();
    if (auto admitted = admit(caller, active.value()); !admitted) return admitted.error();
    if (!grants_) return Error{ErrorCode::session_illegal_transition};
    auto result = grants_->release_all(active.value().consumer, incarnation, deadline_ms, reason, now(),
                                       transport_active());
    if (result && selection_) publish_projection_stop(active.value().consumer);
    return result;
}

core::Result<void> ControlService::resume_grants(
    const BusName& caller, std::uint64_t incarnation, std::uint64_t barrier) {
    const auto active = require_consumer();
    if (!active) return active.error();
    if (auto admitted = admit(caller, active.value()); !admitted) return admitted.error();
    if (!grants_) return Error{ErrorCode::session_illegal_transition};
    return grants_->resume_grants(incarnation, barrier, now());
}

core::Result<void> ControlService::confirm_screen_retired(
    const BusName& caller, std::uint64_t incarnation, std::uint64_t number,
    std::uint64_t attachment) {
    const auto active = require_consumer();
    if (!active) return active.error();
    if (auto admitted = admit(caller, active.value()); !admitted) return admitted.error();
    if (!grants_) return Error{ErrorCode::session_illegal_transition};
    auto result = grants_->confirm_screen_retired(active.value().consumer, incarnation, number,
                                                  attachment, now());
    if (result) sync_managed_screen_generation();
    return result;
}

std::uint64_t ControlService::on_screen_attached(std::uint64_t attachment) {
    if (!grants_) return 0;
    const auto id = grants_->attach_screen(now(), attachment);
    sync_managed_screen_generation();
    return id;
}

void ControlService::on_screen_detached(std::uint64_t attachment) {
    if (!grants_) return;
    grants_->detach_screen(attachment, now());
    sync_managed_screen_generation();
}

bool ControlService::try_activate_screen() {
    if (!grants_ || !registered_ || !selection_) {
        sync_managed_screen_generation();
        return false;
    }
    const bool open = grants_->try_activate_screen(registered_->consumer, now());
    sync_managed_screen_generation();
    return open && grants_->screen_gate_open();
}

void ControlService::on_screen_session_ended() {
    if (!grants_) return;
    grants_->end_screen_session(now());
    sync_managed_screen_generation();
}

void ControlService::report_screen_receiver_retired(std::uint64_t closed_generation) {
    if (!grants_) return;
    const auto current = screen_generation();
    if (closed_generation == 0 || (closed_generation % 2 == 0) || closed_generation != current) {
        return;
    }
    verified_paused_generation_ = closed_generation;
    if (grants_->screen_retiring_attachment() != 0) {
        grants_->report_screen_receiver_retired(now());
        sync_managed_screen_generation();
    }
}

void ControlService::report_screen_receiver_retired() {
    if (!grants_) return;
    const auto current = screen_generation();
    if (current % 2 == 1) {
        report_screen_receiver_retired(current);
    }
}

bool ControlService::screen_gate_open() const noexcept {
    if (grants_) {
        return grants_->screen_gate_open();
    }
    return screen_generation() % 2 == 0;
}

std::uint64_t ControlService::screen_open_token() const noexcept {
    return grants_ && grants_->screen_gate_open() ? screen_open_token_ : 0ULL;
}

std::uint64_t ControlService::screen_retiring_attachment() const noexcept {
    return grants_ ? grants_->screen_retiring_attachment() : 0;
}

} // namespace aa::ipc
