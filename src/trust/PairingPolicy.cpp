// SPDX-License-Identifier: GPL-3.0-or-later
#include <aa/trust/PairingPolicy.hpp>

#include <chrono>
#include <system_error>

namespace aa::trust {

core::Nanoseconds SteadyClock::now() const noexcept {
    const auto ticks = std::chrono::steady_clock::now().time_since_epoch();
    return core::Nanoseconds{
        std::chrono::duration_cast<std::chrono::nanoseconds>(ticks).count()};
}

void PairingPolicy::note_candidate(TransportIdentity identity) {
    candidate_ = std::move(identity);
}
core::Result<void> PairingPolicy::note_wireless_candidate(const helper::PeerIdentity& peer) {
    TransportIdentity identity{WirelessIdentity{peer.address, peer.adapter}};
    if (!validated_key(identity)) return Error{ErrorCode::trust_unknown_phone};
    note_candidate(std::move(identity));
    return {};
}
bool PairingPolicy::same_wireless_identity(const helper::PeerIdentity& a,
                                         const helper::PeerIdentity& b) const {
    const auto first = validated_key(WirelessIdentity{a.address, a.adapter});
    const auto second = validated_key(WirelessIdentity{b.address, b.adapter});
    return first && second && first.value() == second.value();
}
std::optional<helper::PeerIdentity> PairingPolicy::wireless_identity(core::PhoneId phone) const {
    for (const auto& entry : store_.phones()) {
        if (entry.phone_id != phone) continue;
        if (const auto* wireless = std::get_if<WirelessIdentity>(&entry.identity))
            return helper::PeerIdentity{wireless->bond_address, wireless->adapter};
    }
    return std::nullopt;
}
core::Result<core::PhoneId> PairingPolicy::lookup_wireless(const helper::PeerIdentity& peer) const {
    return store_.lookup_wireless(WirelessIdentity{peer.address, peer.adapter});
}
core::Result<core::PhoneId> PairingPolicy::adopt_wireless(const helper::PeerIdentity& peer,
                                                          std::uint64_t adoption_marker) {
    return store_.approve_adopted(WirelessIdentity{peer.address, peer.adapter}, adoption_marker);
}
core::Result<void> PairingPolicy::finalize_adopted(core::PhoneId phone,
                                                   std::uint64_t adoption_marker) {
    return store_.finalize_adopted(phone, adoption_marker);
}
std::vector<ipc::PhoneDirectory::PendingAdoption> PairingPolicy::pending_adoptions() const {
    std::vector<ipc::PhoneDirectory::PendingAdoption> pending;
    for (const auto& entry : store_.pending_adoptions()) {
        if (const auto* wireless = std::get_if<WirelessIdentity>(&entry.identity)) {
            pending.push_back({entry.phone_id, {wireless->bond_address, wireless->adapter},
                               entry.adoption_marker});
        }
    }
    return pending;
}
core::Result<void> PairingPolicy::retract_adopted(core::PhoneId phone) {
    return store_.forget_phone(phone);
}
std::optional<std::vector<helper::PeerIdentity>> PairingPolicy::approved_wireless() const {
    if (!store_.usable()) return std::nullopt;
    std::vector<helper::PeerIdentity> approved;
    for (const auto& entry : store_.phones()) {
        if (entry.adoption_pending) continue;
        if (const auto* wireless = std::get_if<WirelessIdentity>(&entry.identity))
            approved.push_back({wireless->bond_address, wireless->adapter});
    }
    return approved;
}
std::optional<helper::PeerIdentity> PairingPolicy::pairing_wireless_identity(core::PairingRequestId request) const {
    const auto index = find(request);
    if (index < pending_.size() && pending_[index].reload_epoch == store_.reload_epoch()) {
        if (const auto* wireless = std::get_if<WirelessIdentity>(&pending_[index].identity))
            return helper::PeerIdentity{wireless->bond_address, wireless->adapter};
    }
    return std::nullopt;
}

std::size_t PairingPolicy::find(core::PairingRequestId request) const {
    for (std::size_t index = 0; index < pending_.size(); ++index) {
        if (pending_[index].request == request) {
            return index;
        }
    }
    return pending_.size();
}

void PairingPolicy::drop_at(std::size_t index) {
    for (std::size_t tail = index + 1; tail < pending_.size(); ++tail) {
        pending_[tail - 1] = std::move(pending_[tail]);
    }
    pending_.pop_back();
}

bool PairingPolicy::has_pending(core::PairingRequestId request) const {
    return find(request) < pending_.size();
}

std::vector<core::PairingRequestId> PairingPolicy::reap_expired() {
    expired_peers_.clear();
    std::vector<core::PairingRequestId> expired;
    for (std::size_t index = 0; index < pending_.size();) {
        if (this->expired(pending_[index])) {
            if (const auto* wireless = std::get_if<WirelessIdentity>(&pending_[index].identity)) {
                expired_peers_.push_back({pending_[index].request,
                    helper::PeerIdentity{wireless->bond_address, wireless->adapter}});
            }
            expired.push_back(pending_[index].request);
            drop_at(index);  // rejected and never persisted
            continue;
        }
        ++index;
    }
    return expired;
}

std::optional<helper::PeerIdentity> PairingPolicy::take_expired_wireless_identity(
    core::PairingRequestId request) {
    for (auto it = expired_peers_.begin(); it != expired_peers_.end(); ++it) {
        if (it->first == request) {
            auto peer = std::move(it->second);
            expired_peers_.erase(it);
            return peer;
        }
    }
    return std::nullopt;
}

core::Result<void> PairingPolicy::forget(core::PhoneId phone) {
    // The revocation invalidates every outstanding request bound to the SAME
    // canonical identity. Matching is by match_key (never variant equality
    // or phone id) and is prepared BEFORE persistence: the ids are dropped
    // and exposed only after the revocation lands (durable success or the
    // committed-but-not-durable error), so a pre-replacement failure leaves
    // the pending table and the invalidated buffer untouched.
    std::optional<std::string> key;
    std::optional<helper::RevocationV1> snapshot;
    revocation_.reset();
    for (const auto& entry : store_.phones()) {
        if (entry.phone_id == phone) {
            key = match_key(entry.identity);
            snapshot = helper::RevocationV1{phone, entry.identity};
            break;
        }
    }
    std::vector<core::PairingRequestId> doomed;
    if (key.has_value()) {
        for (const auto& pending : pending_) {
            if (match_key(pending.identity) == key.value()) {
                doomed.push_back(pending.request);
            }
        }
    }
    const auto saved = store_.forget_phone(phone);
    const bool landed = saved.has_value() ||
                        saved.error().code() == ErrorCode::trust_store_not_durable;
    if (landed) {
        revocation_ = std::move(snapshot);
        for (const auto request : doomed) {
            const std::size_t index = find(request);
            if (index < pending_.size()) {
                drop_at(index);
            }
            invalidated_.push_back(request);
        }
    }
    return saved;
}

core::Result<std::vector<std::map<std::string, std::string>>> PairingPolicy::list_phones() const {
    return list_approved_phones(store_);
}

std::optional<helper::RevocationV1> PairingPolicy::take_revocation_v1() {
    auto result = std::move(revocation_);
    revocation_.reset();
    return result;
}

std::vector<core::PairingRequestId> PairingPolicy::take_invalidated_pairings() {
    std::vector<core::PairingRequestId> drained;
    drained.swap(invalidated_);
    return drained;
}

core::Result<void> PairingPolicy::pairing_requested(core::PairingRequestId request) {
    // Expiry is swept exclusively via reap_expired() so every dropped id is
    // propagated to the caller (gate release + PairingClosed) instead of being
    // discarded here behind the caller's back.
    if (!request) {
        return Error{ErrorCode::invalid_argument};
    }
    if (find(request) < pending_.size()) {
        return Error{ErrorCode::trust_rejected};  // one binding per one-time id
    }
    if (!candidate_.has_value()) {
        // Fail closed: a request with no presented phone approves nothing.
        return Error{ErrorCode::trust_unknown_phone};
    }
    const auto wired_class = classify_wired_key(identity_key(*candidate_));
    if (wired_class == WiredKeyClass::malformed) {
        return Error{ErrorCode::trust_unknown_phone};
    }
    if (wired_class == WiredKeyClass::port_only) {
        // Normal pairing has no separate port-only consent; reject before prompting.
        return Error{ErrorCode::trust_port_only_requires_opt_in};
    }
    if (pending_.size() >= kMaxPending) {
        return Error{ErrorCode::ipc_queue_full};
    }
    const core::Nanoseconds now = clock_.now();
    pending_.push_back(Pending{
        request, *candidate_,
        core::Nanoseconds{now.count + core::to_nanoseconds(kConfirmWindow).count}, store_.reload_epoch()});
    return {};
}

// The single liveness predicate for a pending request: past its deadline, or its bound
// store snapshot was invalidated by a reload. Used by the sweep, validate_pairing and
// pairing_confirmed, so no caller can disagree about whether a request is still live.
bool PairingPolicy::expired(const Pending& pending) const {
    return clock_.now().count > pending.deadline.count || pending.reload_epoch != store_.reload_epoch();
}

core::Result<void> PairingPolicy::validate_pairing(core::PairingRequestId request) {
    const auto index = find(request);
    if (index >= pending_.size()) return Error{ErrorCode::trust_unknown_phone};
    if (this->expired(pending_[index])) {
        drop_at(index); // Caller releases the gate and emits PairingClosed.
        return Error{ErrorCode::session_pairing_timeout};
    }
    return {};
}

core::Result<core::PhoneId> PairingPolicy::pairing_confirmed(core::PairingRequestId request) {
    return confirm_with_retries(request, 0);
}

PairingPolicy::~PairingPolicy() {
    if (write_.valid()) {
        write_.wait();
        (void)poll_approval();
    }
}

core::Result<core::PhoneId> PairingPolicy::confirm_with_retries(core::PairingRequestId request, int retries) {
    if (store_.approving_) return Error{ErrorCode::ipc_queue_full};
    committed_pairing_.reset();
    const auto live = validate_pairing(request);
    if (!live) return live.error();
    const auto index = find(request);
    // The identity bound at request time is what gets approved; the candidate
    // slot may have changed since and is never consulted here (no TOCTOU;
    // SNAPSHOT-ONLY PAIRING CONTRACT in PairingPolicy.hpp).
    const TransportIdentity identity = std::move(pending_[index].identity);
    drop_at(index);
    // The worker owns a private copy; only the file is shared with the live store,
    // through the write sequencer. The live store refuses every other mutation
    // until poll_approval() publishes the result.
    snapshot_ = std::make_unique<ApprovedPhoneStore>(store_.path_);
    snapshot_->phones_ = store_.phones_;
    snapshot_->next_phone_id_ = store_.next_phone_id_;
    snapshot_->usable_ = store_.usable_;
    snapshot_->sequencer_ = store_.sequencer_;
    try {
        write_ = std::async(std::launch::async, [copy = snapshot_.get(), identity, retries] {
            auto result = copy->approve(identity);
            if (!result && result.error().code() == ErrorCode::trust_store_not_durable) {
                for (int attempt = 0; attempt < retries; ++attempt) {
                    if (copy->sync_directory()) return core::Result<core::PhoneId>{copy->phones().back().phone_id};
                }
            }
            return result;
        });
    } catch (const std::system_error&) {
        snapshot_.reset();
        return Error{ErrorCode::trust_store_io};
    }
    store_.approving_ = true;
    // The copy still lists a phone whose off-owner forget was prepared earlier,
    // and this newer document replaces that one. Supersede the forget now, so it
    // is never applied (reported done) and then undone by the published copy.
    ++store_.mutation_epoch_;
    write_.wait_for(kReplyBudget);
    return poll_approval();
}

core::Result<core::PhoneId> PairingPolicy::poll_approval() {
    if (!write_.valid()) return Error{ErrorCode::trust_rejected};
    if (write_.wait_for(std::chrono::milliseconds{0}) != std::future_status::ready)
        return Error{ErrorCode::trust_approval_pending};
    const auto result = write_.get();
    store_.approving_ = false;
    if (result || result.error().code() == ErrorCode::trust_store_not_durable) {
        // approve_impl appends exactly one row when replacement landed.
        if (!result) committed_pairing_ = snapshot_->phones().back().phone_id;
        store_.phones_ = std::move(snapshot_->phones_);
        store_.next_phone_id_ = snapshot_->next_phone_id_;
        ++store_.mutation_epoch_;
    }
    snapshot_.reset();
    return result;
}

void PairingPolicy::pairing_cancelled(core::PairingRequestId request) {
    const std::size_t index = find(request);
    if (index < pending_.size()) {
        drop_at(index);  // cancelled pairings never reach the store
    }
}

} // namespace aa::trust
