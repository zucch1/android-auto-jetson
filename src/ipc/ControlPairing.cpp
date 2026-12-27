// SPDX-License-Identifier: GPL-3.0-or-later
#include <aa/ipc/ControlService.hpp>
#include <algorithm>

namespace aa::ipc {
core::Result<core::PairingRequestId> ControlService::request_add_phone(const BusName& caller) {
    const auto active = require_consumer();
    if (!active) return active.error();
    const auto admitted = admit(caller, active.value());
    if (!admitted) return admitted.error();
    // Managed mode refuses AA Bluetooth pairing windows (docs/resource-handoff.md §4.2).
    // A managed wired approval is opened by the receiver when its probe refuses
    // a never-approved USB phone (open_wired_prompt, #455), never by the consumer.
    if (grants_) return Error{ErrorCode::session_illegal_transition};
    // Room for the one tracked retirement an enrolment can leave behind.
    if (revocations_.size() >= 256) return Error{ErrorCode::ipc_queue_full};
    // Reap before allocation so expired requests release their admission slots.
    for (const auto expired : phones_.reap_expired()) {
        const auto peer = phones_.take_expired_wireless_identity(expired);
        retire_failed_pairing(active.value().consumer, expired, peer);
        (void)gate_.cancel({active.value().consumer, active.value().name}, expired);
        events_.emit(PairingClosed{expired});
        finalize_pairing_outcome(expired, "expired");
    }
    const auto request = gate_.request({active.value().consumer, active.value().name});
    if (!request) {
        events_.emit(DiagnosticEmitted{DiagnosticSeverity::warning, "pairing_request_denied", 0});
        return request.error();
    }
    std::optional<helper::PeerIdentity> prepared_peer;
    if (confirmation_ != nullptr) {
        const auto peer = confirmation_->prepare(active.value().consumer, request.value());
        core::Result<void> noted = peer ? core::Result<void>{} : core::Result<void>{peer.error()};
        if (peer && peer.value()) {
            prepared_peer = *peer.value();
            noted = revocation_blocks(*peer.value()) ? core::Result<void>{Error{ErrorCode::trust_rejected}} :
                                                     phones_.note_wireless_candidate(*peer.value());
        }
        if (!noted) {
            retire_failed_pairing(active.value().consumer, request.value(), prepared_peer);
            (void)gate_.cancel({active.value().consumer, active.value().name}, request.value());
            return noted.error();
        }
    }
    const auto bound = phones_.pairing_requested(request.value());
    if (!bound) {
        (void)gate_.cancel({active.value().consumer, active.value().name}, request.value());
        retire_failed_pairing(active.value().consumer, request.value(), prepared_peer);
        events_.emit(DiagnosticEmitted{DiagnosticSeverity::warning, "pairing_request_denied", 0});
        return bound.error();
    }
    const auto captured_peer = phones_.pairing_wireless_identity(request.value());
    if (captured_peer && revocation_blocks(*captured_peer)) {
        phones_.pairing_cancelled(request.value());
        (void)gate_.cancel({active.value().consumer, active.value().name}, request.value());
        retire_failed_pairing(active.value().consumer, request.value(), captured_peer);
        return Error{ErrorCode::trust_rejected};
    }
    record_pairing_pending(request.value(), active.value().consumer);
    events_.emit(PairingRequested{request.value()});
    events_.emit(DiagnosticEmitted{DiagnosticSeverity::info, "pairing_requested", request.value().value});
    return request;
}

core::Result<void> ControlService::confirm_phone_pairing(const BusName& caller, core::PairingRequestId request) {
    const auto active = require_consumer();
    if (!active) return active.error();
    const auto admitted = admit(caller, active.value());
    if (!admitted) return admitted.error();
    if (grants_ && !phones_.presents_candidates()) return Error{ErrorCode::session_illegal_transition};
    if (revocations_.size() >= 256) return Error{ErrorCode::ipc_queue_full};
    // A managed wired prompt (#455) never involves the Bluetooth helper.
    helper::Confirmation* const confirmation = is_wired_prompt(request) ? nullptr : confirmation_;
    const auto peer = phones_.pairing_wireless_identity(request);
    if (peer && revocation_blocks(*peer)) return Error{ErrorCode::trust_rejected};
    if (saving_) return Error{ErrorCode::ipc_queue_full};
    const auto opened = gate_.confirm({active.value().consumer, active.value().name}, request);
    if (!opened) {
        events_.emit(DiagnosticEmitted{DiagnosticSeverity::warning, "pairing_request_denied", request.value});
        return opened.error();
    }
    const auto live = phones_.validate_pairing(request);
    if (!live) {
        retire_failed_pairing(active.value().consumer, request, peer);
        (void)gate_.cancel({active.value().consumer, active.value().name}, request);
        events_.emit(PairingClosed{request});
        finalize_pairing_outcome(
            request, live.error().code() == ErrorCode::session_pairing_timeout ? "expired" : "failed");
        return live.error();
    }
    if (confirmation != nullptr) {
        const auto granted = confirmation->confirmed(active.value().consumer, request);
        if (!granted) {
            // No approval has been persisted: retire the pending snapshot too.
            phones_.pairing_cancelled(request);
            retire_failed_pairing(active.value().consumer, request, peer);
            (void)gate_.cancel({active.value().consumer, active.value().name}, request);
            events_.emit(PairingClosed{request});
            finalize_pairing_outcome(request, "failed");
            events_.emit(DiagnosticEmitted{DiagnosticSeverity::warning, "pairing_helper_failed", request.value});
            return granted.error();
        }
        // The helper RPC may outlive the request's deadline or its live binding. Revalidate with
        // the same predicate before anything opens: an expired request retires the authority the
        // helper just activated (comparison enrolment has not persisted anything yet either).
        const auto still_live = phones_.validate_pairing(request);
        if (!still_live) {
            phones_.pairing_cancelled(request);
            retire_failed_pairing(active.value().consumer, request, peer);
            (void)gate_.cancel({active.value().consumer, active.value().name}, request);
            events_.emit(PairingClosed{request});
            finalize_pairing_outcome(
                request, still_live.error().code() == ErrorCode::session_pairing_timeout ? "expired"
                                                                                         : "failed");
            return still_live.error();
        }
    }
    if (confirmation && confirmation->requires_comparison()) {
        open_pairing_ = OpenPairing{request, {}, phones_.pairing_wireless_identity(request),
            now() + std::chrono::seconds(60)};
        open_pairing_->awaiting_acceptance = true;
        events_.emit(PairingOpened{request});
        return {};
    }
    return persist_pairing(active.value(), request);
}

namespace {
std::string_view retraction_outcome(StoreRetraction retraction) {
    switch (retraction) {
    case StoreRetraction::durable: return "retracted";
    case StoreRetraction::not_durable: return "not_durable";
    case StoreRetraction::failed: break;
    }
    return "retraction_failed";
}
} // namespace

core::Result<void> ControlService::persist_pairing(const Registered& active, core::PairingRequestId request) {
    const bool comparison = open_pairing_ && open_pairing_->request == request && open_pairing_->awaiting_acceptance;
    // Captured before pairing_confirmed() consumes the pending snapshot.
    const auto compared_peer = comparison ? open_pairing_->peer : phones_.pairing_wireless_identity(request);
    SavingApproval job{active, request, comparison, compared_peer};
    auto approved = phones_.pairing_confirmed(request);
    if (!approved && approved.error().code() == ErrorCode::trust_approval_pending) {
        saving_ = job;
        open_pairing_.reset();
        return approved.error();
    }
    return finish_approval(job, approved);
}

void ControlService::poll_approval() {
    if (!saving_) return;
    auto approved = phones_.poll_approval();
    if (!approved && approved.error().code() == ErrorCode::trust_approval_pending) return;
    auto job = *saving_;
    saving_.reset();
    if (!registered_ || registered_->consumer != job.owner.consumer) {
        // The registration ended during the write. The store keeps what it can keep (consent was
        // given), but nothing opens for the next owner. The teardown released the helper source:
        // a comparison bond is settled by reconciliation against the store, as when the owner is
        // lost during the commit step.
        const auto withdrawn = phones_.approval_withdrawn();
        const bool landed = approved || (!withdrawn && approved.error().code() == ErrorCode::trust_store_not_durable);
        if (approved) events_.emit(DiagnosticEmitted{DiagnosticSeverity::info, "pairing_approved", job.request.value});
        if (!job.comparison) {
            finalize_pairing_outcome(job.request, approved ? "approved" : withdrawn ? retraction_outcome(*withdrawn)
                                                  : landed ? "not_durable" : "failed");
            return;
        }
        finalize_pairing_outcome(job.request, withdrawn ? retraction_outcome(*withdrawn) : !landed ? "failed"
                                 : approved && confirmation_->reconciles() ? "approved_commit_failed"
                                                                           : "retraction_failed");
        if (!landed) retire_acknowledged_pairing(job.owner.consumer, job.request, job.peer);
        request_reconcile();
        return;
    }
    if (finish_approval(job, approved) && job.comparison) finish_comparison(job.request);
}

core::Result<void> ControlService::finish_approval(const SavingApproval& job,
    core::Result<core::PhoneId> approved) {
    const auto& [active, request, comparison, compared_peer] = job;
    bool durable = true;
    const auto withdrawn = approved ? std::nullopt : phones_.approval_withdrawn();
    if (withdrawn) {
        events_.emit(DiagnosticEmitted{DiagnosticSeverity::warning, "pairing_approval_not_durable", request.value});
        if (comparison) events_.emit(DiagnosticEmitted{DiagnosticSeverity::warning, "pairing_commit_failed", request.value});
    }
    if (!approved && approved.error().code() == ErrorCode::trust_store_not_durable) {
        if (const auto committed = phones_.committed_pairing()) {
            approved = *committed;
            durable = false;
            events_.emit(DiagnosticEmitted{DiagnosticSeverity::warning, "pairing_approval_not_durable", request.value});
        }
    }
    if (!approved) {
        if (confirmation_ != nullptr && !is_wired_prompt(request)) {
            // A comparison bond was acknowledged before this write: retire it with tracking.
            if (comparison) retire_acknowledged_pairing(active.consumer, request, compared_peer);
            else retire_failed_pairing(active.consumer, request, compared_peer);
        }
        (void)gate_.cancel({active.consumer, active.name}, request);
        events_.emit(PairingClosed{request});
        const std::string_view outcome =
            withdrawn ? retraction_outcome(*withdrawn)
            : approved.error().code() == ErrorCode::trust_store_not_durable ? "not_durable"
            : approved.error().code() == ErrorCode::session_pairing_timeout ? "expired"
                                                                            : "failed";
        finalize_pairing_outcome(request, outcome);
        events_.emit(DiagnosticEmitted{DiagnosticSeverity::warning, "pairing_request_denied", request.value});
        return approved.error();
    }
    open_pairing_ = OpenPairing{request, approved.value(), phones_.wireless_identity(approved.value()),
                               now() + std::chrono::seconds(60)};
    if (!comparison) {
        events_.emit(PairingOpened{request});
        finalize_pairing_outcome(request, durable ? "approved" : "not_durable");
    }
    events_.emit(DiagnosticEmitted{DiagnosticSeverity::info, comparison ? "pairing_approved" : "pairing_opened", request.value});
    return {};
}

core::Result<std::map<std::string, std::string>> ControlService::pairing_candidate(
    const BusName& caller, core::PairingRequestId request) {
    const auto active = require_consumer();
    if (!active) return active.error();
    const auto admitted = admit(caller, active.value());
    if (!admitted) return admitted.error();
    const auto held = gate_.pending({active.value().consumer, active.value().name}, request);
    if (!held) return held.error();
    // A wireless request has no wired candidate. Refuse without touching it:
    // cancelling here would spend the gate id and drop the policy snapshot
    // without retiring the helper binding prepare() made (#141 B1).
    if (!phones_.presents_candidates()) return Error{ErrorCode::trust_not_wired_candidate};
    // The policy's liveness predicate: an expired request presents nothing (ConfirmPhonePairing
    // then reports the timeout and closes it through the usual path).
    const auto live = phones_.validate_pairing(request);
    auto candidate = live ? phones_.pairing_candidate(request) : std::nullopt;
    if (!candidate) {
        // Expired or unbound: close the one-time request now so its gate slot is released.
        phones_.pairing_cancelled(request);
        (void)gate_.cancel({active.value().consumer, active.value().name}, request);
        events_.emit(PairingClosed{request});
        finalize_pairing_outcome(
            request, (!live && live.error().code() == ErrorCode::session_pairing_timeout) ? "expired"
                                                                                           : "failed");
        return live ? Error{ErrorCode::trust_unknown_phone} : live.error();
    }
    events_.emit(DiagnosticEmitted{DiagnosticSeverity::info, "pairing_candidate_presented", request.value});
    return std::move(*candidate);
}

core::Result<void> ControlService::cancel_phone_pairing(const BusName& caller, core::PairingRequestId request) {
    const auto active = require_consumer();
    if (!active) return active.error();
    const auto admitted = admit(caller, active.value());
    if (!admitted) return admitted.error();
    if (saving_ && saving_->request == request) return Error{ErrorCode::trust_approval_pending};
    const auto closed = gate_.cancel({active.value().consumer, active.value().name}, request);
    if (!closed) {
        events_.emit(DiagnosticEmitted{DiagnosticSeverity::warning, "pairing_request_denied", request.value});
        return closed.error();
    }
    auto peer = phones_.pairing_wireless_identity(request);
    if (!peer && open_pairing_ && open_pairing_->request == request) peer = open_pairing_->peer;
    phones_.pairing_cancelled(request);
    if (open_pairing_ && open_pairing_->request == request) open_pairing_.reset();
    retire_failed_pairing(active.value().consumer, request, peer);
    events_.emit(PairingClosed{request});
    finalize_pairing_outcome(request, "cancelled");
    events_.emit(DiagnosticEmitted{DiagnosticSeverity::info, "pairing_closed", request.value});
    return {};
}

core::Result<void> ControlService::forget_phone(const BusName& caller, core::PhoneId phone) {
    const auto active = require_consumer(phone);
    if (!active) return active.error();
    const auto admitted = admit(caller, active.value());
    if (!admitted) return admitted.error();
    if (!phone) return Error{ErrorCode::invalid_argument};
    return revoke_phone(active.value(), phone);
}
core::Result<void> ControlService::revoke_phone(const Registered& active, core::PhoneId phone,
                                                StoreRetraction* store_retraction,
                                                core::PairingRequestId retracting_request) {
    if (store_retraction) *store_retraction = StoreRetraction::failed;
    for (auto it = revocations_.begin(); it != revocations_.end(); ++it) {
        if (it->snapshot.phone != phone) continue;
        if (store_retraction) {
            *store_retraction = it->not_durable ? StoreRetraction::not_durable : StoreRetraction::durable;
        }
        const auto seq = it->ap_sequence;
        const bool ap_was_pending = it->progress.ap == helper::RevocationLeg::pending;
        const bool defer_ap = seq && ap_was_pending && seq < latest_pending_ap_sequence();
        const auto retried = attempt_revocation(*it, defer_ap);
        const bool ap_completed = !defer_ap && ap_was_pending &&
            it->progress.ap == helper::RevocationLeg::complete;
        const bool not_durable = it->not_durable;
        if (!it->progress.complete()) {
            it->next_attempt = now() + std::chrono::milliseconds{250};
            request_reconcile();
        }
        if (it->progress.complete()) revocations_.erase(it);
        if (ap_completed) settle_older_ap_revocations(seq);
        return not_durable ? core::Result<void>{Error{ErrorCode::trust_store_not_durable}} : retried;
    }
    for (auto it = completed_revocations_.begin(); it != completed_revocations_.end(); ++it) {
        if (it->phone != phone) continue;
        const bool not_durable = it->not_durable;
        if (store_retraction) {
            *store_retraction = not_durable ? StoreRetraction::not_durable : StoreRetraction::durable;
        }
        completed_revocations_.erase(it);
        return not_durable ? core::Result<void>{Error{ErrorCode::trust_store_not_durable}} : core::Result<void>{};
    }
    if (revocations_.size() >= 256) return Error{ErrorCode::ipc_queue_full};
    const auto forgotten = phones_.forget(phone);
    const bool landed = forgotten || forgotten.error().code() == ErrorCode::trust_store_not_durable;
    if (!landed) return forgotten.error();
    if (selection_ && selection_->phone == phone) publish_projection_stop(active.consumer);
    for (auto& [transport, phones] : attached_) {
        if (std::erase(phones, phone)) events_.emit(PhonesChanged{});
    }
    if (store_retraction) {
        *store_retraction = forgotten.has_value() ? StoreRetraction::durable : StoreRetraction::not_durable;
    }
    const auto snapshot = phones_.take_revocation_v1();
    const auto peer = snapshot ? helper::revocation_peer(*snapshot) : std::nullopt;
    auto closed = phones_.take_invalidated_pairings();
    if (open_pairing_ && (open_pairing_->phone == phone || (peer && open_pairing_->peer &&
            phones_.same_wireless_identity(*peer, *open_pairing_->peer)))) {
        if (std::find(closed.begin(), closed.end(), open_pairing_->request) == closed.end())
            closed.push_back(open_pairing_->request);
        open_pairing_.reset();
    }
    std::sort(closed.begin(), closed.end(), [](auto a, auto b) { return a.value < b.value; });
    closed.erase(std::unique(closed.begin(), closed.end()), closed.end());
    for (const auto request : closed) {
        (void)gate_.cancel({active.consumer, active.name}, request);
        events_.emit(PairingClosed{request});
        if (request != retracting_request) {
            finalize_pairing_outcome(request, "cancelled");
        }
    }
    core::Result<void> external;
    {
        if (!snapshot || snapshot->phone != phone) {
            events_.emit(DiagnosticEmitted{DiagnosticSeverity::error, "phone_revocation_snapshot_missing", phone.value});
            external = Error{ErrorCode::helper_protocol_mismatch};
        } else {
            helper::RevocationProgress progress;
            if (peer) progress.bond = helper::RevocationLeg::pending;
            progress.retirements.reserve(closed.size());
            for (const auto request : closed) progress.retirements.push_back({active.consumer, request});
            const auto seq = next_ap_sequence_++;
            revocations_.push_back({*snapshot, progress, !forgotten.has_value(), 0,
                                    std::chrono::steady_clock::time_point::min(), seq});
            const bool ap_was_pending = revocations_.back().progress.ap == helper::RevocationLeg::pending;
            external = attempt_revocation(revocations_.back());
            const bool ap_completed = ap_was_pending &&
                revocations_.back().progress.ap == helper::RevocationLeg::complete;
            if (revocations_.back().progress.complete()) {
                revocations_.pop_back();
            } else {
                // Pace the first background retry so a slow AP shutdown settles
                // promptly in refresh_consumer_owner() without firing inside
                // immediate synchronous follow-up calls (#371).
                revocations_.back().failures = 1;
                revocations_.back().next_attempt = now() + std::chrono::milliseconds{250};
                // The store no longer approves the identity: the next reconciliation (on the next
                // refresh, whatever happened to the RevokePeerV1 fast path) resolves the bond leg.
                if (peer) request_reconcile();
            }
            if (ap_completed) settle_older_ap_revocations(seq);
        }
    }
    if (!forgotten) return forgotten.error();
    if (!external) return external.error();
    events_.emit(DiagnosticEmitted{DiagnosticSeverity::info, "phone_forgotten", phone.value});
    return {};
}

namespace {
bool exact_mac(std::string_view text) {
    if (text.size() != 17) return false;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (i % 3 == 2 ? c != ':' : !((c >= '0' && c <= '9') || (c >= 'A' && c <= 'F'))) return false;
    }
    return true;
}
} // namespace

bool ControlService::recover_pending_adoptions() {
    if (!grants_ || confirmation_ == nullptr) return phones_.pending_adoptions().empty();
    bool all_resolved = true;
    for (const auto& entry : phones_.pending_adoptions()) {
        const auto committed = confirmation_->adopt_committed(entry.peer);
        if (!committed) {
            // Inconclusive/unavailable helper: keep adoption_pending and defer reconciliation.
            all_resolved = false;
            continue;
        }
        const auto settled = committed.value()
                                 ? phones_.finalize_adopted(entry.phone, entry.marker)
                                 : phones_.retract_adopted(entry.phone);
        if (!settled) all_resolved = false;
    }
    return all_resolved && phones_.pending_adoptions().empty();
}

core::Result<core::PhoneId> ControlService::lookup_phone(const BusName& caller,
                                                         std::string_view address,
                                                         std::string_view adapter) {
    const auto active = require_consumer();
    if (!active) return active.error();
    if (auto admitted = admit(caller, active.value()); !admitted) return admitted.error();
    if (!grants_) return Error{ErrorCode::session_illegal_transition};
    if (!exact_mac(address) || !exact_mac(adapter)) return Error{ErrorCode::ipc_malformed_request};
    recover_pending_adoptions();
    return phones_.lookup_wireless(helper::PeerIdentity{std::string{address}, std::string{adapter}});
}

core::Result<core::PhoneId> ControlService::adopt_bonded_phone(const BusName& caller,
                                                               std::string_view address,
                                                               std::string_view adapter) {
    const auto active = require_consumer();
    if (!active) return active.error();
    if (auto admitted = admit(caller, active.value()); !admitted) return admitted.error();
    if (!grants_) return Error{ErrorCode::session_illegal_transition};
    if (!exact_mac(address) || !exact_mac(adapter)) return Error{ErrorCode::ipc_malformed_request};
    const auto owner = active.value().consumer;
    if (grants_->barrier_raised() || !grants_->permits_session(ResourceKind::bluetooth, owner)) {
        return Error{ErrorCode::ipc_stale_state};
    }
    if (revocations_.size() >= 256) return Error{ErrorCode::ipc_queue_full};
    const helper::PeerIdentity peer{std::string{address}, std::string{adapter}};
    if (revocation_blocks(peer)) return Error{ErrorCode::trust_rejected};
    if (confirmation_ == nullptr) return Error{ErrorCode::helper_unavailable};
    if (saving_) return Error{ErrorCode::ipc_queue_full};
    if (!recover_pending_adoptions()) return Error{ErrorCode::helper_unavailable};
    const auto existing = phones_.lookup_wireless(peer);
    if (!existing) return existing.error();
    if (existing.value().value != 0) return Error{ErrorCode::session_illegal_transition};

    const core::PairingRequestId request{next_adoption_request_++};
    if (!request) return Error{ErrorCode::ipc_queue_full};
    // Step 1: prepared (helper verifies exact Paired+Bonded under current BlueZ incarnation).
    const auto token = confirmation_->prepare_adopt(owner, request, peer);
    if (!token) return token.error();
    // Step 2: provisional (helper journals 'P' intent with prior revocation state).
    if (const auto prov = confirmation_->provisional_adopt(owner, request, token.value()); !prov) {
        (void)confirmation_->abort_adopt(owner, request, token.value());
        return prov.error();
    }
    // Step 3: stored (receiver durably writes trust row with adoption_marker and adoption_pending=true;
    // invisible to LookupPhone/ListPhones/StartSession until Step 4 commits).
    const auto stored = phones_.adopt_wireless(peer, token.value());
    if (!stored) {
        (void)confirmation_->abort_adopt(owner, request, token.value());
        recover_pending_adoptions();
        return stored.error();
    }
    const auto phone_id = stored.value();
    // bluetooth revoke before committed wins (§4.2).
    if (grants_->barrier_raised() || !grants_->permits_session(ResourceKind::bluetooth, owner)) {
        (void)confirmation_->abort_adopt(owner, request, token.value());
        (void)phones_.retract_adopted(phone_id);
        return Error{ErrorCode::ipc_stale_state};
    }
    // Step 4: committed (helper atomically flips intent to 'C', admits to managed-bonds, clears revocation).
    if (const auto committed = confirmation_->commit_adopt(owner, request, token.value(), token.value());
        !committed) {
        (void)confirmation_->abort_adopt(owner, request, token.value());
        recover_pending_adoptions();
        return committed.error();
    }
    // Finalize locally: clear adoption_pending so the committed phone becomes visible.
    if (const auto finalized = phones_.finalize_adopted(phone_id, token.value()); !finalized) {
        return finalized.error();
    }
    return phone_id;
}
}

namespace aa::ipc {
core::Result<core::PairingRequestId> ControlService::open_wired_prompt() {
    if (!grants_ || !registered_ || !phones_.presents_candidates()) {
        return Error{ErrorCode::session_illegal_transition};
    }
    const BoundConsumer bound_consumer{registered_->consumer, registered_->name};
    const auto request = gate_.request(bound_consumer);
    if (!request) {
        events_.emit(DiagnosticEmitted{DiagnosticSeverity::warning, "wired_approval_prompt_failed", 0});
        return request.error();
    }
    if (const auto bound = phones_.pairing_requested(request.value()); !bound) {
        (void)gate_.cancel(bound_consumer, request.value());
        events_.emit(DiagnosticEmitted{DiagnosticSeverity::warning, "wired_approval_prompt_failed", 0});
        return bound.error();
    }
    wired_prompts_.push_back(request.value());
    record_pairing_pending(request.value(), registered_->consumer);
    events_.emit(PairingRequested{request.value()});
    events_.emit(DiagnosticEmitted{DiagnosticSeverity::info, "wired_approval_prompted", request.value().value});
    return request;
}

void ControlService::close_wired_prompt(core::PairingRequestId request) {
    if (!registered_ || !is_wired_prompt(request)) return;
    const BoundConsumer bound_consumer{registered_->consumer, registered_->name};
    if (!gate_.pending(bound_consumer, request)) return;
    phones_.pairing_cancelled(request);
    (void)gate_.cancel(bound_consumer, request);
    events_.emit(PairingClosed{request});
    finalize_pairing_outcome(request, "cancelled");
    events_.emit(DiagnosticEmitted{DiagnosticSeverity::info, "wired_approval_phone_detached", request.value});
}

std::optional<std::string> ControlService::recorded_pairing_outcome(core::PairingRequestId request) const {
    for (const auto& record : pairing_outcomes_) {
        if (record.request == request) return record.outcome;
    }
    return std::nullopt;
}
} // namespace aa::ipc
