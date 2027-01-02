// SPDX-License-Identifier: GPL-3.0-or-later
#include <aa/ipc/ResourceGrants.hpp>

#include <algorithm>
#include <charconv>
#include <limits>
#include <sys/random.h>

namespace aa::ipc {

namespace {

[[nodiscard]] bool is_valid_term_string(std::string_view value) noexcept {
    for (const char ch : value) {
        const auto byte = static_cast<unsigned char>(ch);
        if (byte < 0x20U || byte == 0x7FU) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool parse_positive_u32(std::string_view text, std::uint32_t& out) noexcept {
    if (text.empty() || (text.size() > 1 && text.front() == '0')) {
        return false;
    }
    std::uint32_t value = 0;
    const auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (ec != std::errc{} || ptr != text.data() + text.size() || value == 0) {
        return false;
    }
    out = value;
    return true;
}

[[nodiscard]] bool validate_terms(const std::map<std::string, std::string>& terms,
                                  std::uint32_t* retire_ms_out) noexcept {
    constexpr std::size_t kMaxTermEntries = 32;
    if (terms.size() > kMaxTermEntries) {
        return false;
    }
    for (const auto& [key, value] : terms) {
        if (key.empty() || !is_valid_term_string(key) || !is_valid_term_string(value)) {
            return false;
        }
        if (key == "retire_ms") {
            std::uint32_t parsed = 0;
            if (!parse_positive_u32(value, parsed)) {
                return false;
            }
            if (retire_ms_out != nullptr) {
                *retire_ms_out = parsed;
            }
        }
    }
    return true;
}

} // namespace

bool is_refusal_reason(std::string_view reason) noexcept {
    return reason == "busy" || reason == "user_declined" || reason == "not_now" ||
           reason == "sleeping" || reason == "policy";
}

bool is_revocation_reason(std::string_view reason) noexcept {
    return reason == "user" || reason == "other_app" || reason == "sleep" ||
           reason == "shutdown" || reason == "policy";
}

bool is_release_or_unproven_reason(std::string_view reason) noexcept {
    return reason == "revoked" || reason == "session_ended" || reason == "hardware_busy" ||
           reason == "hardware_lost" || reason == "helper_unavailable" ||
           reason == "deadline_missed" || reason == "quarantine" ||
           reason == "registration_ended";
}

std::uint64_t ResourceGrantCore::generate_incarnation() noexcept {
    std::uint64_t value = 0;
    for (int attempt = 0; attempt < 8 && value == 0; ++attempt) {
        const ssize_t n = ::getrandom(&value, sizeof(value), 0);
        if (n != static_cast<ssize_t>(sizeof(value))) {
            value = 0;
        }
    }
    if (value == 0) {
        const auto now = Clock::now().time_since_epoch().count();
        value = static_cast<std::uint64_t>(now) ^ 0x9E3779B97F4A7C15ULL;
        if (value == 0) {
            value = 1;
        }
    }
    return value;
}

ResourceGrantCore::ResourceGrantCore(std::uint64_t incarnation, ResourceProofHooks* hooks,
                                     EmitFn on_change)
    : incarnation_(incarnation != 0 ? incarnation : generate_incarnation()),
      hooks_(hooks),
      on_change_(std::move(on_change)) {
    for (const auto kind : kAllResources) {
        auto& s = slot(kind);
        s.kind = kind;
        s.state = ResourceState::unproven;
        // Allocate a unique initial baseline reconciliation operation fence (§2.3).
        s.pending_retire_operation = s.next_operation++;
    }
}

ResourceState ResourceGrantCore::state_of(ResourceKind kind) const noexcept {
    return slot(kind).state;
}

ResourceGrantCore::Clock::time_point ResourceGrantCore::add_ms(Clock::time_point base,
                                                               std::uint32_t ms) noexcept {
    const auto duration = std::chrono::milliseconds{ms};
    const auto max_tp = Clock::time_point::max();
    if (max_tp - base <= duration) {
        return max_tp;
    }
    return base + duration;
}

std::uint64_t ResourceGrantCore::deadline_ms_left(Clock::time_point deadline,
                                                  Clock::time_point now) noexcept {
    if (deadline == Clock::time_point::max() || now >= deadline) {
        return 0;
    }
    const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(deadline - now);
    return remaining.count() > 0 ? static_cast<std::uint64_t>(remaining.count()) : 1ULL;
}

void ResourceGrantCore::emit(core::ConsumerId registration, ResourceKind kind,
                             std::uint64_t number, ResourceState state,
                             std::string_view reason) {
    if (on_change_) {
        on_change_(ResourceChangedEvent{incarnation_, registration, kind, number, state,
                                        std::string{reason}});
    }
}

void ResourceGrantCore::record_retired(core::ConsumerId registration, ResourceKind kind,
                                       std::uint64_t grant, ResourceState final_state,
                                       std::string_view reason) {
    if (!registration || grant == 0) {
        return;
    }
    auto it = std::find_if(history_.begin(), history_.end(), [&](const RegistrationHistory& h) {
        return h.registration == registration;
    });
    if (it == history_.end()) {
        if (history_.size() >= kMaxTrackedRegistrations) {
            history_.pop_front();
        }
        history_.push_back(RegistrationHistory{registration, {}});
        it = std::prev(history_.end());
    }
    for (auto& existing : it->entries) {
        if (existing.resource == kind && existing.grant == grant) {
            existing.final_state = final_state;
            existing.reason = std::string{reason};
            return;
        }
    }
    const auto same = [&](const RetiredGrant& entry) { return entry.resource == kind; };
    if (std::count_if(it->entries.begin(), it->entries.end(), same) >=
        static_cast<std::ptrdiff_t>(kMaxHistoryPerRegistration)) {
        it->entries.erase(std::find_if(it->entries.begin(), it->entries.end(), same));
    }
    it->entries.push_back(
        RetiredGrant{registration, kind, grant, final_state, std::string{reason}});
}

const ResourceGrantCore::RetiredGrant* ResourceGrantCore::find_retired(
    ResourceKind kind, std::uint64_t grant) const noexcept {
    for (const auto& reg : history_) {
        for (const auto& entry : reg.entries) {
            if (entry.resource == kind && entry.grant == grant) {
                return &entry;
            }
        }
    }
    return nullptr;
}

std::optional<core::ConsumerId> ResourceGrantCore::find_grant_owner(
    ResourceKind kind, std::uint64_t grant) const noexcept {
    if (grant == 0) {
        return std::nullopt;
    }
    const auto& s = slot(kind);
    if (s.grant == grant && s.owner) {
        return s.owner;
    }
    if (s.pending_replacement && s.pending_replacement->grant == grant) {
        return s.pending_replacement->registration;
    }
    if (const auto* retired = find_retired(kind, grant)) {
        return retired->registration;
    }
    return std::nullopt;
}

void ResourceGrantCore::cancel_pending_replacement(Slot& s, std::string_view reason) {
    if (!s.pending_replacement) {
        return;
    }
    const auto pending = std::move(*s.pending_replacement);
    s.pending_replacement.reset();
    record_retired(pending.registration, s.kind, pending.grant, ResourceState::released, reason);
    emit(pending.registration, s.kind, pending.grant, ResourceState::released, reason);
}

void ResourceGrantCore::complete_release(Slot& s, std::string_view reason) {
    const auto owner = s.owner;
    const auto old_grant = s.grant;
    const auto final_reason = reason.empty()
                                  ? (s.release_reason.empty() ? std::string{"revoked"} : s.release_reason)
                                  : std::string{reason};

    s.owner = {};
    s.grant = 0;
    s.active_operation = 0;
    s.pending_retire_operation = 0;
    s.held_hardware = false;
    s.use_cleanup_pending = false;
    s.terms.clear();
    s.reason.clear();
    s.release_reason.clear();
    s.deadline = Clock::time_point::max();
    if (s.kind == ResourceKind::screen) {
        screen_.active_attachment = 0;
        screen_.active_grant = 0;
        screen_.active_fence = {};
        screen_.retiring_attachment = 0;
        screen_.retiring_grant = 0;
        screen_.receiver_retired = false;
        screen_.infotainment_retired = false;
        screen_.retiring_fence.reset();
    }

    if (old_grant != 0) {
        record_retired(owner, s.kind, old_grant, ResourceState::released, final_reason);
    }
    emit(owner, s.kind, old_grant, ResourceState::released, final_reason);

    if (s.pending_replacement && !barrier_raised_) {
        const auto next = std::move(*s.pending_replacement);
        s.pending_replacement.reset();
        s.state = ResourceState::granted;
        s.owner = next.registration;
        s.grant = next.grant;
        s.want_id = 0;
        s.terms = next.terms;
        emit(next.registration, s.kind, next.grant, ResourceState::granted, "");
        return;
    }
    if (s.pending_replacement) {
        cancel_pending_replacement(s, "revoked");
    }
    s.state = ResourceState::idle;
    emit(owner, s.kind, 0, ResourceState::idle, "");
}

void ResourceGrantCore::mark_unproven(Slot& s, std::string_view reason) {
    const auto effective = reason.empty() ? std::string_view{"hardware_lost"} : reason;
    s.state = ResourceState::unproven;
    s.reason = std::string{effective};
    s.deadline = Clock::time_point::max();
    s.active_operation = 0;
    s.use_cleanup_pending = false;
    if (s.grant != 0) {
        record_retired(s.owner, s.kind, s.grant, ResourceState::unproven, effective);
    }
    cancel_pending_replacement(s, effective);
    emit(s.owner, s.kind, s.grant, ResourceState::unproven, effective);
}

void ResourceGrantCore::start_revoke(Slot& s, Clock::time_point deadline,
                                     std::string_view revocation_reason,
                                     std::string_view release_reason,
                                     Clock::time_point now) {
    const bool needs_proof = s.held_hardware || s.state == ResourceState::acquiring ||
                             s.state == ResourceState::active || s.use_cleanup_pending;
    s.state = ResourceState::revoking;
    s.want_id = 0;
    s.active_operation = 0;
    s.use_cleanup_pending = false;
    s.pending_retire_operation = s.next_operation++;
    s.reason = std::string{revocation_reason};
    s.release_reason = std::string{release_reason};
    s.deadline = deadline;

    const OperationFence retire_fence{
        GrantFence{incarnation_, s.owner, s.kind, s.grant}, s.pending_retire_operation};
    if (s.kind == ResourceKind::screen) {
        if (screen_.active_attachment != 0) {
            screen_.retiring_attachment = screen_.active_attachment;
            screen_.retiring_grant = screen_.active_grant;
            screen_.active_attachment = 0;
            screen_.active_grant = 0;
            screen_.active_fence = {};
            screen_.receiver_retired = false;
            screen_.infotainment_retired = false;
        }
        if (screen_.retiring_attachment != 0) {
            screen_.retiring_fence = retire_fence;
        }
    }
    RetireOutcome outcome = needs_proof ? RetireOutcome::pending : RetireOutcome::released;
    if (hooks_ != nullptr && hooks_->handles(s.kind)) {
        outcome = hooks_->begin_retire(retire_fence, revocation_reason);
    }
    if (s.kind == ResourceKind::screen && screen_.retiring_attachment != 0 &&
        outcome != RetireOutcome::unproven) {
        if (outcome == RetireOutcome::released) {
            screen_.receiver_retired = true;
        }
        outcome = (screen_.receiver_retired && screen_.infotainment_retired)
                      ? RetireOutcome::released
                      : RetireOutcome::pending;
    }

    if (outcome == RetireOutcome::released) {
        complete_release(s, release_reason);
        return;
    }
    if (outcome == RetireOutcome::unproven) {
        mark_unproven(s, "hardware_lost");
        return;
    }
    emit(s.owner, s.kind, s.grant, ResourceState::revoking, revocation_reason);
    if (now >= s.deadline) {
        mark_unproven(s, "deadline_missed");
    }
}

void ResourceGrantCore::poll_deadlines(Clock::time_point now) {
    for (const auto kind : kAllResources) {
        auto& s = slot(kind);
        if (s.state == ResourceState::revoking && now >= s.deadline) {
            mark_unproven(s, "deadline_missed");
        }
    }
}

std::map<std::string, std::string> ResourceGrantCore::format_barrier_summary(
    core::ConsumerId registration, Clock::time_point now, bool transport_active) const {
    std::string revoking_list;
    std::string unproven_list;
    for (const auto kind : kAllResources) {
        const auto& s = slot(kind);
        if (s.state == ResourceState::revoking) {
            if (!revoking_list.empty()) revoking_list.push_back(',');
            revoking_list.append(to_string(kind));
        } else if (s.state == ResourceState::unproven) {
            if (!unproven_list.empty()) unproven_list.push_back(',');
            unproven_list.append(to_string(kind));
        }
    }
    // The selection closes synchronously, but its worker or wireless runtime
    // may still be unwinding. Transport retirement cannot prove any grant.
    if (barrier_raised_ && transport_active) {
        auto& list = now >= barrier_deadline_ ? unproven_list : revoking_list;
        if (!list.empty()) list.push_back(',');
        list.append("transport");
    }
    std::string outcome = "released";
    if (!revoking_list.empty()) {
        outcome = "revoking";
    } else if (!unproven_list.empty()) {
        outcome = "unproven";
    }
    return {
        {"incarnation", std::to_string(incarnation_)},
        {"registration", std::to_string(registration.value)},
        {"barrier", std::to_string(barrier_raised_ ? barrier_generation_ : 0ULL)},
        {"outcome", std::move(outcome)},
        {"revoking", std::move(revoking_list)},
        {"unproven", std::move(unproven_list)},
        {"deadline_ms_left",
         std::to_string(barrier_raised_ ? deadline_ms_left(barrier_deadline_, now) : 0ULL)},
    };
}

std::map<std::string, std::string> ResourceGrantCore::format_revoke_reply(
    const Slot& s, core::ConsumerId registration, std::uint64_t grant,
    Clock::time_point now) const {
    if (s.grant == grant &&
        (s.state == ResourceState::revoking || s.state == ResourceState::unproven)) {
        return {
            {"incarnation", std::to_string(incarnation_)},
            {"registration", std::to_string(registration.value)},
            {"resource", std::string{to_string(s.kind)}},
            {"grant", std::to_string(grant)},
            {"state", std::string{to_string(s.state)}},
            {"reason", s.reason},
            {"deadline_ms_left",
             std::to_string(s.state == ResourceState::revoking
                                ? deadline_ms_left(s.deadline, now)
                                : 0ULL)},
        };
    }
    if (const auto* retired = find_retired(s.kind, grant)) {
        return {
            {"incarnation", std::to_string(incarnation_)},
            {"registration", std::to_string(retired->registration.value)},
            {"resource", std::string{to_string(retired->resource)}},
            {"grant", std::to_string(retired->grant)},
            {"state", std::string{to_string(retired->final_state)}},
            {"reason", retired->reason},
            {"deadline_ms_left", "0"},
        };
    }
    return {
        {"incarnation", std::to_string(incarnation_)},
        {"registration", std::to_string(registration.value)},
        {"resource", std::string{to_string(s.kind)}},
        {"grant", std::to_string(grant)},
        {"state", "released"},
        {"reason", "revoked"},
        {"deadline_ms_left", "0"},
    };
}

std::map<std::string, std::string> ResourceGrantCore::get_resources(
    core::ConsumerId registration, Clock::time_point now, bool transport_active) {
    poll_deadlines(now);
    auto summary = format_barrier_summary(registration, now, transport_active);
    std::map<std::string, std::string> result{
        {"incarnation", std::to_string(incarnation_)},
        {"registration", std::to_string(registration.value)},
        {"barrier", std::to_string(barrier_raised_ ? barrier_generation_ : 0ULL)},
        {"barrier.outcome", summary.at("outcome")},
        {"barrier.revoking", summary.at("revoking")},
        {"barrier.unproven", summary.at("unproven")},
        {"barrier.deadline_ms_left", summary.at("deadline_ms_left")},
    };
    for (const auto kind : kAllResources) {
        const auto& s = slot(kind);
        const std::string prefix = std::string{to_string(kind)} + ".";
        result.emplace(prefix + "state", std::string{to_string(s.state)});
        result.emplace(prefix + "grant", std::to_string(s.grant));
        result.emplace(prefix + "want_id",
                       std::to_string(s.state == ResourceState::wanted ? s.want_id : 0ULL));
        result.emplace(prefix + "reason", s.reason);
        result.emplace(prefix + "deadline_ms_left",
                       std::to_string(s.state == ResourceState::revoking
                                          ? deadline_ms_left(s.deadline, now)
                                          : 0ULL));
        if (s.pending_replacement) {
            result.emplace(prefix + "pending_grant",
                           std::to_string(s.pending_replacement->grant));
        }
    }
    result.emplace("screen.attachment",
                   std::to_string(screen_.active_attachment ? screen_.active_attachment : screen_.attached));
    result.emplace("screen.retiring_attachment", std::to_string(screen_.retiring_attachment));
    result.emplace("screen.gate", screen_gate_open() ? "open" : "closed");
    return result;
}

core::Result<std::uint64_t> ResourceGrantCore::grant_resource(
    core::ConsumerId registration, std::uint64_t incarnation, std::string_view resource,
    std::uint64_t want_id, std::uint64_t replaces,
    const std::map<std::string, std::string>& terms, Clock::time_point now) {
    if (incarnation != incarnation_) {
        return Error{ErrorCode::ipc_stale_incarnation};
    }
    const auto kind = parse_resource_kind(resource);
    if (!kind.has_value()) {
        return Error{ErrorCode::ipc_malformed_request};
    }
    std::uint32_t retire_ms = kDefaultRetireDeadlineMs;
    if (!validate_terms(terms, &retire_ms)) {
        return Error{ErrorCode::ipc_malformed_request};
    }
    poll_deadlines(now);

    if (replaces != 0) {
        if (const auto owner = find_grant_owner(*kind, replaces);
            owner.has_value() && *owner != registration) {
            return Error{ErrorCode::ipc_peer_unauthorized};
        }
    }

    if (barrier_raised_) {
        return Error{ErrorCode::ipc_stale_state};
    }

    auto& s = slot(*kind);
    if (s.state == ResourceState::revoking || s.state == ResourceState::unproven) {
        return Error{ErrorCode::ipc_stale_state};
    }

    const std::uint64_t expected_want = s.state == ResourceState::wanted ? s.want_id : 0ULL;
    const std::uint64_t expected_grant =
        (s.state == ResourceState::granted || s.state == ResourceState::acquiring ||
         s.state == ResourceState::active)
            ? s.grant
            : 0ULL;
    if (want_id != expected_want || replaces != expected_grant) {
        return Error{ErrorCode::ipc_stale_state};
    }

    const std::uint64_t new_grant = s.next_grant++;
    if (replaces == 0) {
        s.state = ResourceState::granted;
        s.owner = registration;
        s.grant = new_grant;
        s.want_id = 0;
        s.active_operation = 0;
        s.held_hardware = false;
        s.use_cleanup_pending = false;
        s.terms = terms;
        s.reason.clear();
        s.release_reason.clear();
        s.deadline = Clock::time_point::max();
        emit(registration, *kind, new_grant, ResourceState::granted, "");
        return new_grant;
    }

    // G7: Replacement terms take effect only after the old hold is proven released.
    s.pending_replacement = PendingReplacement{registration, new_grant, terms};
    start_revoke(s, add_ms(now, retire_ms), "policy", "revoked", now);
    return new_grant;
}

core::Result<void> ResourceGrantCore::refuse_resource(
    core::ConsumerId registration, std::uint64_t incarnation, std::string_view resource,
    std::uint64_t want_id, std::string_view reason, Clock::time_point now) {
    if (incarnation != incarnation_) {
        return Error{ErrorCode::ipc_stale_incarnation};
    }
    const auto kind = parse_resource_kind(resource);
    if (!kind.has_value() || want_id == 0 || !is_refusal_reason(reason)) {
        return Error{ErrorCode::ipc_malformed_request};
    }
    poll_deadlines(now);
    if (barrier_raised_) {
        return Error{ErrorCode::ipc_stale_state};
    }
    auto& s = slot(*kind);
    if (s.state != ResourceState::wanted || s.want_id != want_id) {
        return Error{ErrorCode::ipc_stale_state};
    }
    s.state = ResourceState::refused;
    s.want_id = 0;
    s.reason = std::string{reason};
    emit(registration, *kind, 0, ResourceState::refused, reason);
    return {};
}

core::Result<std::map<std::string, std::string>> ResourceGrantCore::revoke_resource(
    core::ConsumerId registration, std::uint64_t incarnation, std::string_view resource,
    std::uint64_t number, std::uint32_t deadline_ms, std::string_view reason,
    Clock::time_point now) {
    if (incarnation != incarnation_) {
        return Error{ErrorCode::ipc_stale_incarnation};
    }
    const auto kind = parse_resource_kind(resource);
    if (!kind.has_value() || number == 0 || !is_revocation_reason(reason)) {
        return Error{ErrorCode::ipc_malformed_request};
    }
    poll_deadlines(now);

    auto& s = slot(*kind);
    if (s.grant == number) {
        if (s.owner != registration) {
            return Error{ErrorCode::ipc_peer_unauthorized};
        }
        const auto candidate = add_ms(now, deadline_ms);
        if (s.state == ResourceState::granted || s.state == ResourceState::acquiring ||
            s.state == ResourceState::active) {
            start_revoke(s, candidate, reason, "revoked", now);
            return format_revoke_reply(s, registration, number, now);
        }
        if (s.state == ResourceState::revoking) {
            // Explicit revoke of the closing hold cancels any pending replacement.
            cancel_pending_replacement(s, "revoked");
            // G5: a second revoke can only shorten the fixed monotonic deadline.
            if (candidate < s.deadline) {
                s.deadline = candidate;
            }
            if (now >= s.deadline) {
                mark_unproven(s, "deadline_missed");
            }
            return format_revoke_reply(s, registration, number, now);
        }
        if (s.state == ResourceState::unproven) {
            return format_revoke_reply(s, registration, number, now);
        }
    }

    if (s.pending_replacement && s.pending_replacement->grant == number) {
        if (s.pending_replacement->registration != registration) {
            return Error{ErrorCode::ipc_peer_unauthorized};
        }
        cancel_pending_replacement(s, "revoked");
        return format_revoke_reply(s, registration, number, now);
    }

    if (const auto* retired = find_retired(*kind, number)) {
        if (retired->registration != registration) {
            return Error{ErrorCode::ipc_peer_unauthorized};
        }
        return format_revoke_reply(s, registration, number, now);
    }

    return Error{ErrorCode::ipc_malformed_request};
}

core::Result<std::map<std::string, std::string>> ResourceGrantCore::get_grant(
    core::ConsumerId registration, std::uint64_t incarnation, std::string_view resource,
    std::uint64_t number, Clock::time_point now) {
    if (incarnation != incarnation_) {
        return Error{ErrorCode::ipc_stale_incarnation};
    }
    const auto kind = parse_resource_kind(resource);
    if (!kind.has_value() || number == 0) {
        return Error{ErrorCode::ipc_malformed_request};
    }
    poll_deadlines(now);

    const auto& s = slot(*kind);
    if (s.grant == number) {
        if (s.owner != registration) {
            return Error{ErrorCode::ipc_peer_unauthorized};
        }
        return std::map<std::string, std::string>{
            {"incarnation", std::to_string(incarnation_)},
            {"registration", std::to_string(s.owner.value)},
            {"resource", std::string{to_string(*kind)}},
            {"grant", std::to_string(number)},
            {"state", std::string{to_string(s.state)}},
            {"reason", s.reason},
            {"deadline_ms_left",
             std::to_string(s.state == ResourceState::revoking
                                ? deadline_ms_left(s.deadline, now)
                                : 0ULL)},
        };
    }

    if (s.pending_replacement && s.pending_replacement->grant == number) {
        if (s.pending_replacement->registration != registration) {
            return Error{ErrorCode::ipc_peer_unauthorized};
        }
        return std::map<std::string, std::string>{
            {"incarnation", std::to_string(incarnation_)},
            {"registration", std::to_string(s.pending_replacement->registration.value)},
            {"resource", std::string{to_string(*kind)}},
            {"grant", std::to_string(number)},
            {"state", "pending_replacement"},
            {"replacing", std::to_string(s.grant)},
            {"reason", ""},
            {"deadline_ms_left",
             std::to_string(s.state == ResourceState::revoking
                                ? deadline_ms_left(s.deadline, now)
                                : 0ULL)},
        };
    }

    if (const auto* retired = find_retired(*kind, number)) {
        if (retired->registration != registration) {
            return Error{ErrorCode::ipc_peer_unauthorized};
        }
        return std::map<std::string, std::string>{
            {"incarnation", std::to_string(incarnation_)},
            {"registration", std::to_string(retired->registration.value)},
            {"resource", std::string{to_string(*kind)}},
            {"grant", std::to_string(number)},
            {"state", std::string{to_string(retired->final_state)}},
            {"reason", retired->reason},
            {"deadline_ms_left", "0"},
        };
    }

    return Error{ErrorCode::ipc_malformed_request};
}

core::Result<std::map<std::string, std::string>> ResourceGrantCore::release_all(
    core::ConsumerId registration, std::uint64_t incarnation, std::uint32_t deadline_ms,
    std::string_view reason, Clock::time_point now, bool transport_active) {
    if (incarnation != incarnation_) {
        return Error{ErrorCode::ipc_stale_incarnation};
    }
    if (!is_revocation_reason(reason)) {
        return Error{ErrorCode::ipc_malformed_request};
    }
    poll_deadlines(now);

    const auto candidate = add_ms(now, deadline_ms);
    if (!barrier_raised_) {
        barrier_raised_ = true;
        ++barrier_generation_;
        barrier_deadline_ = candidate;
    } else if (candidate < barrier_deadline_) {
        barrier_deadline_ = candidate;
    }

    for (const auto kind : kAllResources) {
        auto& s = slot(kind);
        cancel_pending_replacement(s, "revoked");
        if (s.state == ResourceState::wanted || s.state == ResourceState::refused) {
            s.state = ResourceState::idle;
            s.want_id = 0;
            s.reason.clear();
            emit(registration, kind, 0, ResourceState::idle, "");
        } else if (s.state == ResourceState::granted || s.state == ResourceState::acquiring ||
                   s.state == ResourceState::active) {
            start_revoke(s, candidate, reason, "revoked", now);
        } else if (s.state == ResourceState::revoking) {
            if (candidate < s.deadline) {
                s.deadline = candidate;
            }
            if (now >= s.deadline) {
                mark_unproven(s, "deadline_missed");
            }
        }
    }

    return format_barrier_summary(registration, now, transport_active);
}

core::Result<void> ResourceGrantCore::resume_grants(std::uint64_t incarnation,
                                                    std::uint64_t barrier,
                                                    Clock::time_point now) {
    if (incarnation != incarnation_) {
        return Error{ErrorCode::ipc_stale_incarnation};
    }
    if (barrier != barrier_generation_) {
        return Error{ErrorCode::ipc_stale_state};
    }
    if (barrier_raised_) {
        poll_deadlines(now);
        barrier_raised_ = false;
        barrier_deadline_ = Clock::time_point::max();
    }
    return {};
}

void ResourceGrantCore::on_registration_ended(core::ConsumerId registration,
                                              Clock::time_point now) {
    poll_deadlines(now);
    // Raise a fresh barrier generation so a re-registering consumer must read
    // GetResources and explicitly lower the new barrier before granting.
    barrier_raised_ = true;
    ++barrier_generation_;
    screen_.visible = true;
    const auto deadline = add_ms(now, kDefaultRetireDeadlineMs);
    barrier_deadline_ = deadline;

    for (const auto kind : kAllResources) {
        auto& s = slot(kind);
        cancel_pending_replacement(s, "registration_ended");
        if (s.state == ResourceState::wanted || s.state == ResourceState::refused) {
            s.state = ResourceState::idle;
            s.want_id = 0;
            s.reason.clear();
            emit(registration, kind, 0, ResourceState::idle, "");
        } else if (s.state == ResourceState::granted || s.state == ResourceState::acquiring ||
                   s.state == ResourceState::active) {
            start_revoke(s, deadline, "registration_ended", "registration_ended", now);
        } else if (s.state == ResourceState::revoking && deadline < s.deadline) {
            s.deadline = deadline; // the earliest one counts, as in ReleaseAll
        }
    }
}

core::Result<void> ResourceGrantCore::report_baseline_clean(const OperationFence& fence) {
    if (fence.grant.incarnation != incarnation_) {
        return Error{ErrorCode::ipc_stale_incarnation};
    }
    if (fence.grant.grant != 0 || fence.grant.registration || fence.operation == 0) {
        return Error{ErrorCode::ipc_malformed_request};
    }
    auto& s = slot(fence.grant.resource);
    if (s.state != ResourceState::unproven || s.grant != 0 ||
        s.pending_retire_operation != fence.operation) {
        return Error{ErrorCode::ipc_stale_state};
    }
    s.state = ResourceState::idle;
    s.pending_retire_operation = 0;
    s.reason.clear();
    emit(core::ConsumerId{}, fence.grant.resource, 0, ResourceState::released, "revoked");
    emit(core::ConsumerId{}, fence.grant.resource, 0, ResourceState::idle, "");
    return {};
}

core::Result<OperationFence> ResourceGrantCore::report_baseline_quarantine(ResourceKind kind) {
    auto& s = slot(kind);
    if ((s.state != ResourceState::unproven && s.state != ResourceState::idle) || s.grant != 0) {
        return Error{ErrorCode::session_illegal_transition};
    }
    s.state = ResourceState::unproven;
    s.pending_retire_operation = s.next_operation++;
    s.reason = "quarantine";
    emit(core::ConsumerId{}, kind, 0, ResourceState::unproven, "quarantine");
    return OperationFence{GrantFence{incarnation_, core::ConsumerId{}, kind, 0},
                          s.pending_retire_operation};
}

core::Result<std::uint64_t> ResourceGrantCore::request_resource(ResourceKind kind,
                                                                core::ConsumerId registration,
                                                                Clock::time_point now) {
    poll_deadlines(now);
    if (barrier_raised_) {
        return Error{ErrorCode::ipc_stale_state};
    }
    auto& s = slot(kind);
    if (s.state != ResourceState::idle && s.state != ResourceState::refused) {
        return Error{ErrorCode::session_illegal_transition};
    }
    s.state = ResourceState::wanted;
    s.want_id = s.next_want_id++;
    s.reason.clear();
    emit(registration, kind, 0, ResourceState::wanted, "");
    return s.want_id;
}

core::Result<OperationFence> ResourceGrantCore::begin_acquire(ResourceKind kind,
                                                              Clock::time_point now) {
    poll_deadlines(now);
    if (barrier_raised_) {
        return Error{ErrorCode::ipc_stale_state};
    }
    auto& s = slot(kind);
    if (s.state != ResourceState::granted || s.grant == 0 || s.use_cleanup_pending) {
        return Error{ErrorCode::session_illegal_transition};
    }
    s.state = ResourceState::acquiring;
    s.held_hardware = true;
    s.active_operation = s.next_operation++;
    emit(s.owner, kind, s.grant, ResourceState::acquiring, "");
    return OperationFence{GrantFence{incarnation_, s.owner, kind, s.grant}, s.active_operation};
}

bool ResourceGrantCore::confirm_acquired(const OperationFence& fence, Clock::time_point now) {
    poll_deadlines(now);
    auto& s = slot(fence.grant.resource);
    const bool same_live_op = !barrier_raised_ && fence.grant.incarnation == incarnation_ &&
                              s.owner == fence.grant.registration &&
                              s.grant == fence.grant.grant &&
                              s.active_operation == fence.operation &&
                              fence.operation != 0;
    if (same_live_op && s.state == ResourceState::active && !s.use_cleanup_pending) {
        // Idempotent duplicate confirmation of the currently active operation.
        return true;
    }
    if (!same_live_op || s.state != ResourceState::acquiring) {
        // G2: late completion changes no state and starts its own effect's cleanup.
        if (hooks_ != nullptr && hooks_->handles(s.kind)) {
            hooks_->retire_late_effect(fence);
        }
        return false;
    }
    s.state = ResourceState::active;
    emit(s.owner, s.kind, s.grant, ResourceState::active, "");
    return true;
}

core::Result<OperationFence> ResourceGrantCore::end_use(const OperationFence& fence,
                                                        Clock::time_point now,
                                                        std::string_view reason) {
    poll_deadlines(now);
    auto& s = slot(fence.grant.resource);
    if (fence.grant.incarnation != incarnation_ ||
        (s.state != ResourceState::acquiring && s.state != ResourceState::active) ||
        s.use_cleanup_pending ||
        s.owner != fence.grant.registration || s.grant != fence.grant.grant ||
        s.active_operation != fence.operation || fence.operation == 0) {
        return Error{ErrorCode::ipc_stale_state};
    }
    s.active_operation = 0;
    s.use_cleanup_pending = true;
    s.pending_retire_operation = s.next_operation++;
    const OperationFence retire_fence{fence.grant, s.pending_retire_operation};
    // Fail-closed: an absent proof hook never counts as proven cleanup.
    RetireOutcome outcome = RetireOutcome::pending;
    if (hooks_ != nullptr && hooks_->handles(s.kind)) {
        outcome = hooks_->begin_retire(retire_fence, reason);
    }
    if (s.kind == ResourceKind::screen && screen_.retiring_attachment != 0 &&
        outcome != RetireOutcome::unproven) {
        if (outcome == RetireOutcome::released) {
            screen_.receiver_retired = true;
        }
        outcome = (screen_.receiver_retired && screen_.infotainment_retired)
                      ? RetireOutcome::released
                      : RetireOutcome::pending;
    }
    if (outcome == RetireOutcome::released) {
        s.state = ResourceState::granted;
        s.held_hardware = false;
        s.use_cleanup_pending = false;
        s.pending_retire_operation = 0;
        emit(s.owner, s.kind, s.grant, ResourceState::granted, reason);
        return retire_fence;
    }
    if (outcome == RetireOutcome::unproven) {
        mark_unproven(s, "hardware_lost");
        return retire_fence;
    }
    // Waiting for correlated cleanup proof before the next acquiring (§2.2).
    return retire_fence;
}

std::optional<OperationFence> ResourceGrantCore::pending_retire_fence(
    ResourceKind kind) const noexcept {
    const auto& s = slot(kind);
    if (s.pending_retire_operation == 0) {
        return std::nullopt;
    }
    if (s.state == ResourceState::unproven ||
        (s.grant != 0 && (s.state == ResourceState::revoking || s.use_cleanup_pending))) {
        return OperationFence{GrantFence{incarnation_, s.owner, s.kind, s.grant},
                              s.pending_retire_operation};
    }
    return std::nullopt;
}

void ResourceGrantCore::report_hardware_lost(ResourceKind kind, std::string_view reason,
                                             Clock::time_point now) {
    poll_deadlines(now);
    auto& s = slot(kind);
    const auto effective = is_release_or_unproven_reason(reason) ? reason : std::string_view{"hardware_lost"};
    // §5 failure table: interface busy at acquire returns to granted after proof,
    // preserving infotainment's live grant for retry.
    if (effective == "hardware_busy" && s.state == ResourceState::acquiring &&
        !s.use_cleanup_pending && s.grant != 0) {
        s.active_operation = 0;
        s.use_cleanup_pending = true;
        s.pending_retire_operation = s.next_operation++;
        s.reason = "hardware_busy";
        const OperationFence retire_fence{
            GrantFence{incarnation_, s.owner, s.kind, s.grant}, s.pending_retire_operation};
        RetireOutcome outcome = RetireOutcome::pending;
        if (hooks_ != nullptr && hooks_->handles(s.kind)) {
            outcome = hooks_->begin_retire(retire_fence, "hardware_busy");
        }
        if (outcome == RetireOutcome::released) {
            s.state = ResourceState::granted;
            s.held_hardware = false;
            s.use_cleanup_pending = false;
            s.pending_retire_operation = 0;
            s.reason.clear();
            emit(s.owner, s.kind, s.grant, ResourceState::granted, "hardware_busy");
        } else if (outcome == RetireOutcome::unproven) {
            mark_unproven(s, "hardware_busy");
        }
        return;
    }
    if (s.grant == 0 && s.state != ResourceState::unproven &&
        (effective == "helper_unavailable" || effective == "quarantine")) {
        s.want_id = 0;
        s.pending_retire_operation = s.next_operation++;
        mark_unproven(s, effective);
    } else if (s.state == ResourceState::granted || s.state == ResourceState::acquiring ||
               s.state == ResourceState::active) {
        start_revoke(s, add_ms(now, kDefaultRetireDeadlineMs), effective, effective, now);
    } else if (s.state == ResourceState::revoking) {
        mark_unproven(s, effective);
    }
}

core::Result<void> ResourceGrantCore::report_proof(const OperationFence& fence,
                                                   bool clean, std::string_view reason,
                                                   Clock::time_point now) {
    if (fence.grant.incarnation != incarnation_) {
        return Error{ErrorCode::ipc_stale_incarnation};
    }
    if (fence.operation == 0) {
        return Error{ErrorCode::ipc_malformed_request};
    }
    poll_deadlines(now);
    auto& s = slot(fence.grant.resource);

    // Baseline reconciliation proof (grant == 0, no registration, unique baseline op).
    if (fence.grant.grant == 0 && !fence.grant.registration) {
        if (s.state != ResourceState::unproven || s.grant != 0 ||
            s.pending_retire_operation != fence.operation) {
            return Error{ErrorCode::ipc_stale_state};
        }
        if (clean) {
            return report_baseline_clean(fence);
        }
        if (reason == "helper_unavailable") {
            if (s.reason != reason) mark_unproven(s, reason);
            return {};
        }
        if (s.reason == "quarantine") return {};
        return report_baseline_quarantine(fence.grant.resource).has_value()
                   ? core::Result<void>{}
                   : core::Result<void>{Error{ErrorCode::session_illegal_transition}};
    }

    if (fence.grant.grant == 0) {
        return Error{ErrorCode::ipc_malformed_request};
    }

    // An attachment needs both owners. Only maybe_complete_screen_retirement
    // clears it before submitting the final clean proof.
    if (clean && s.kind == ResourceKind::screen && screen_.retiring_attachment != 0) {
        return Error{ErrorCode::ipc_stale_state};
    }

    // Proof of grant-preserving cleanup (session end or hardware_busy) returning to granted (§2.2, §5).
    if (s.use_cleanup_pending &&
        (s.state == ResourceState::active || s.state == ResourceState::acquiring)) {
        if (s.owner != fence.grant.registration || s.grant != fence.grant.grant ||
            s.pending_retire_operation != fence.operation) {
            return Error{ErrorCode::ipc_stale_state};
        }
        if (!clean) {
            mark_unproven(s, reason.empty() ? "hardware_lost" : reason);
            return {};
        }
        const std::string emit_reason =
            !reason.empty() ? std::string{reason}
                            : (s.reason.empty() ? std::string{"session_ended"} : s.reason);
        s.state = ResourceState::granted;
        s.held_hardware = false;
        s.use_cleanup_pending = false;
        s.pending_retire_operation = 0;
        s.reason.clear();
        emit(s.owner, s.kind, s.grant, ResourceState::granted, emit_reason);
        return {};
    }

    if (s.state != ResourceState::revoking && s.state != ResourceState::unproven) {
        return Error{ErrorCode::ipc_stale_state};
    }
    if (s.owner != fence.grant.registration || s.grant != fence.grant.grant ||
        s.pending_retire_operation != fence.operation) {
        return Error{ErrorCode::ipc_stale_state};
    }
    if (!clean) {
        if (s.state == ResourceState::unproven && s.reason == reason) return {};
        mark_unproven(s, reason.empty() ? "hardware_lost" : reason);
        return {};
    }
    complete_release(s, reason);
    return {};
}

bool ResourceGrantCore::screen_gate_open() const noexcept {
    const auto& s = slot(ResourceKind::screen);
    return !barrier_raised_ && s.state == ResourceState::active && !s.use_cleanup_pending &&
           screen_.visible && screen_.active_attachment != 0 && screen_.retiring_attachment == 0;
}

void ResourceGrantCore::begin_screen_use_retire(Clock::time_point now) {
    if (screen_.active_attachment == 0) {
        return;
    }
    screen_.retiring_attachment = screen_.active_attachment;
    screen_.retiring_grant = screen_.active_grant;
    const auto active_fence = screen_.active_fence;
    screen_.active_attachment = 0;
    screen_.active_grant = 0;
    screen_.active_fence = {};
    screen_.receiver_retired = false;
    screen_.infotainment_retired = false;
    if (auto retire = end_use(active_fence, now); retire.has_value()) {
        screen_.retiring_fence = retire.value();
    }
}

void ResourceGrantCore::maybe_complete_screen_retirement(Clock::time_point now) {
    if (screen_.retiring_attachment == 0 || !screen_.receiver_retired ||
        !screen_.infotainment_retired) {
        return;
    }
    const auto fence = screen_.retiring_fence;
    screen_.retiring_attachment = 0;
    screen_.retiring_grant = 0;
    screen_.receiver_retired = false;
    screen_.infotainment_retired = false;
    screen_.retiring_fence.reset();
    if (fence.has_value()) {
        (void)report_proof(*fence, true, "", now);
    }
}

std::uint64_t ResourceGrantCore::attach_screen(Clock::time_point now, std::uint64_t attachment) {
    poll_deadlines(now);
    const std::uint64_t id = attachment != 0 ? attachment : screen_.next_attachment++;
    if (id >= screen_.next_attachment) {
        screen_.next_attachment = id + 1;
    }
    if (screen_.active_attachment != 0 && screen_.active_attachment != id) {
        begin_screen_use_retire(now);
    }
    screen_.attached = id;
    return id;
}

void ResourceGrantCore::detach_screen(std::uint64_t attachment, Clock::time_point now) {
    poll_deadlines(now);
    if (attachment == 0) {
        return;
    }
    if (screen_.attached == attachment) {
        screen_.attached = 0;
    }
    if (screen_.active_attachment == attachment) {
        begin_screen_use_retire(now);
    }
}

bool ResourceGrantCore::try_activate_screen(core::ConsumerId registration, Clock::time_point now) {
    poll_deadlines(now);
    if (!screen_.visible || screen_.attached == 0 || screen_.retiring_attachment != 0) {
        return false;
    }
    if (screen_.active_attachment != 0) {
        return screen_gate_open();
    }
    const auto& s = slot(ResourceKind::screen);
    if (barrier_raised_ || s.state != ResourceState::granted || s.owner != registration ||
        s.use_cleanup_pending) {
        return false;
    }
    auto fence = begin_acquire(ResourceKind::screen, now);
    if (!fence) {
        return false;
    }
    if (!confirm_acquired(fence.value(), now)) {
        return false;
    }
    screen_.active_attachment = screen_.attached;
    screen_.active_grant = slot(ResourceKind::screen).grant;
    screen_.active_fence = fence.value();
    return true;
}

void ResourceGrantCore::end_screen_session(Clock::time_point now) {
    poll_deadlines(now);
    if (screen_.active_attachment != 0) {
        begin_screen_use_retire(now);
    }
}

void ResourceGrantCore::report_screen_receiver_retired(Clock::time_point now) {
    poll_deadlines(now);
    if (screen_.retiring_attachment == 0) {
        return;
    }
    screen_.receiver_retired = true;
    maybe_complete_screen_retirement(now);
}

core::Result<void> ResourceGrantCore::confirm_screen_retired(
    core::ConsumerId registration, std::uint64_t incarnation, std::uint64_t number,
    std::uint64_t attachment, Clock::time_point now) {
    if (incarnation != incarnation_) {
        return Error{ErrorCode::ipc_stale_incarnation};
    }
    if (number == 0 || attachment == 0) {
        return Error{ErrorCode::ipc_malformed_request};
    }
    poll_deadlines(now);

    const auto owner = find_grant_owner(ResourceKind::screen, number);
    if (!owner.has_value()) {
        return Error{ErrorCode::ipc_malformed_request};
    }
    if (*owner != registration) {
        return Error{ErrorCode::ipc_peer_unauthorized};
    }
    if (screen_.retiring_attachment == 0 || screen_.retiring_attachment != attachment ||
        screen_.retiring_grant != number) {
        return Error{ErrorCode::ipc_stale_state};
    }
    screen_.infotainment_retired = true;
    maybe_complete_screen_retirement(now);
    return {};
}

} // namespace aa::ipc
