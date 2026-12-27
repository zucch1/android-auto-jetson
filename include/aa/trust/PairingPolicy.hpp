// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Approve-once pairing policy (task 27), wired to the task-21 one-time
// request-id gate through the PhoneDirectory seam.
//
// INVARIANT: the trust store changes ONLY inside pairing_confirmed, and only
// for the SAME one-time request id the PairingGate issued. RequestAddPhone
// (via the existing ControlService/PairingGate path) merely binds the phone
// identity that is currently presenting itself; nothing is persisted until a
// matching ConfirmPhonePairing lands inside the 60 s window. A request whose
// confirm does not arrive within the window is rejected and NOT persisted.
//
// Approve-once semantics: one approval grants reconnect eligibility (the
// store is the reconnect allowlist; known phones reconnect automatically via
// lookup); forget/revoke removes eligibility and persists the removal.
// Unknown phones fail closed — there is no code path that auto-approves.
//
// TRUST MODEL (see Identity.hpp): wired identity is physical-access trust,
// NOT cryptographic proof; USB identifier spoofing is a known, documented
// limitation of the wired trust boundary. Serial-less wired phones need
// separate port-only consent (audit M12): the same descriptor tuple on a port
// cannot distinguish devices. Normal pairing rejects before prompting with
// trust_port_only_requires_opt_in and nothing pending; the weaker grant needs
// a separate explicit call to approve_port_only().
//
// SNAPSHOT-ONLY PAIRING CONTRACT: approval is bound to the canonical identity
// captured when RequestAddPhone succeeds, not to the currently connected
// transport. A candidate swap after the request cannot change what the
// matching confirm approves. ForgetPhone invalidates outstanding requests for
// the forgotten identity. This snapshot-only behavior requires explicit owner
// acceptance.
//
// Time: the policy reads an injected Clock so window expiry is deterministic
// and testable without sleeps. The clock seam lives here (not in aa::session)
// because trust is the lower module.
//
// Ownership/threading: one instance owned by the session thread — the same
// ownership as the ApprovedPhoneStore it mutates and the ControlService that
// drives it (Store.hpp, ControlService.hpp). PairingPolicy has NO internal
// locks: note_candidate(), forget(), pairing_requested/pairing_confirmed/
// pairing_cancelled, reap_expired() and take_invalidated_pairings() (and
// therefore gate reconciliation) MUST all run serialized on that thread.
//
// Slow disk (#90): the approval's file write runs on a worker with a private
// copy of the store. A confirm that outlives kReplyBudget returns
// trust_approval_pending: the request is spent, the phone is not approved yet,
// and poll_approval() publishes the result once the write has ended. Until
// then every other mutation of the store fails with ipc_queue_full.
//
// Durable or withdrawn: the worker itself takes a Bluetooth approval out of the
// file again when it could not be made durable, before anyone hears a result.
// So such an approval never reaches approved_wireless() (what the helper is
// offered), whether or not a consumer, the bus or this object is still there.

#include <aa/core/Ids.hpp>
#include <aa/core/Result.hpp>
#include <aa/core/Time.hpp>
#include <aa/ipc/ControlService.hpp>
#include <aa/trust/Identity.hpp>
#include <aa/trust/Store.hpp>

#include <chrono>
#include <cstddef>
#include <memory>
#include <optional>
#include <thread>
#include <vector>

namespace aa::trust {

// Narrow monotonic-time seam: production wraps steady_clock, tests drive a
// manual clock. Wall-clock time never enters a budget (core/Time contract).
class Clock {
public:
    virtual ~Clock() = default;
    Clock() = default;
    Clock(const Clock&) = delete;
    Clock& operator=(const Clock&) = delete;
    Clock(Clock&&) = delete;
    Clock& operator=(Clock&&) = delete;

    [[nodiscard]] virtual core::Nanoseconds now() const noexcept = 0;
};

class SteadyClock final : public Clock {
public:
    [[nodiscard]] core::Nanoseconds now() const noexcept override;
};

// The pairing policy IS the PhoneDirectory implementation behind
// ControlService::ForgetPhone and the task-21 pairing flow. It owns the
// pending-pairing table and the store mutations.
//
// Error contract (typed, fail closed):
//   - no candidate presented at pairing_requested -> trust_unknown_phone
//   - duplicate request binding                    -> trust_rejected
//   - serial-less (port-only) wired candidate      -> trust_port_only_requires_opt_in
//   - pending table full                           -> ipc_queue_full
//   - confirm of an unbound/already-consumed id    -> trust_unknown_phone
//   - confirm past the 60 s window                 -> session_pairing_timeout
//     (the request is dropped and NOT persisted)
//   - store persistence failure                    -> trust_store_io
//   - store refusal of the bound identity          -> trust_port_only_requires_opt_in
class PairingPolicy final : public ipc::PhoneDirectory {
public:
    static constexpr core::Milliseconds kConfirmWindow{60'000};
    // How long a confirm waits for its write before trust_approval_pending.
    static constexpr std::chrono::milliseconds kReplyBudget{250};

    PairingPolicy(ApprovedPhoneStore& store, const Clock& clock)
        : store_(store), clock_(clock) {}

    // Transport/session side: record the phone identity currently presenting
    // itself for approval (the discovered-but-unapproved phone). The identity
    // is bound at pairing_requested time so a later swap cannot change what an
    // in-flight confirm approves (SNAPSHOT-ONLY PAIRING CONTRACT above).
    void note_candidate(TransportIdentity identity);
    core::Result<void> note_wireless_candidate(const helper::PeerIdentity& peer) override;
    bool same_wireless_identity(const helper::PeerIdentity& a,
                                const helper::PeerIdentity& b) const override;
    std::optional<helper::PeerIdentity> wireless_identity(core::PhoneId phone) const override;
    core::Result<core::PhoneId> lookup_wireless(const helper::PeerIdentity& peer) const override;
    core::Result<core::PhoneId> adopt_wireless(const helper::PeerIdentity& peer,
                                               std::uint64_t adoption_marker) override;
    core::Result<void> finalize_adopted(core::PhoneId phone,
                                        std::uint64_t adoption_marker) override;
    std::vector<PendingAdoption> pending_adoptions() const override;
    core::Result<void> retract_adopted(core::PhoneId phone) override;
    std::optional<std::vector<helper::PeerIdentity>> approved_wireless() const override;
    std::optional<helper::PeerIdentity> pairing_wireless_identity(core::PairingRequestId request) const override;

    [[nodiscard]] const std::optional<TransportIdentity>& candidate() const noexcept {
        return candidate_;
    }

    // ipc::PhoneDirectory — driven by ControlService after the task-21 gate.
    //
    // Revocation invalidates EVERY outstanding request bound to the forgotten
    // identity: forget() matches pending entries by canonical match_key
    // (never variant equality or phone id — migrated opaque records and
    // structured records can carry one canonical key), prepares the matching
    // request ids BEFORE persistence, and drops them only after the
    // revocation lands (durable success or the committed-but-not-durable
    // error). A pre-replacement failure leaves the pending table untouched.
    // Unknown phone ids invalidate nothing; the zero id is invalid_argument.
    // The candidate slot is never consulted or cleared here.
    [[nodiscard]] core::Result<void> forget(core::PhoneId phone) override;
    [[nodiscard]] core::Result<std::vector<std::map<std::string, std::string>>> list_phones()
        const override;
    std::optional<helper::RevocationV1> take_revocation_v1() override;
    [[nodiscard]] core::Result<void> pairing_requested(core::PairingRequestId request) override;
    [[nodiscard]] core::Result<core::PhoneId> pairing_confirmed(
        core::PairingRequestId request) override;
    // Same, with up to `retries` more directory syncs after a not-durable write.
    [[nodiscard]] core::Result<core::PhoneId> confirm_with_retries(core::PairingRequestId request,
                                                                   int retries);
    [[nodiscard]] core::Result<core::PhoneId> poll_approval() override;
    [[nodiscard]] std::optional<ipc::StoreRetraction> approval_withdrawn() const override { return withdrawn_; }
    // The write goes on without this object, on its own copy, and the store
    // refuses every later mutation. For a receiver that is about to exit.
    void abandon_approval() override;
    // Waits up to ipc::kApprovalStopWait for an approval that is still being
    // written (consent was given, so a clean shutdown keeps it), then abandons it.
    ~PairingPolicy() override;
    core::Result<void> validate_pairing(core::PairingRequestId request) override;
    std::optional<core::PhoneId> committed_pairing() const override { return committed_pairing_; }
    void pairing_cancelled(core::PairingRequestId request) override;

    // Drops pendings past the confirm window WITHOUT persisting anything and
    // returns the ids that expired. This is the ONLY expiry sweep: the ids are
    // propagated through the seam (never discarded internally) so the caller
    // can release each one's PairingGate entry and emit PairingClosed before
    // admitting new requests.
    [[nodiscard]] std::vector<core::PairingRequestId> reap_expired() override;
    std::optional<helper::PeerIdentity> take_expired_wireless_identity(
        core::PairingRequestId request) override;

    // Drains the ids forget() invalidated (drain clears the buffer).
    [[nodiscard]] std::vector<core::PairingRequestId> take_invalidated_pairings() override;

    [[nodiscard]] std::size_t pending_count() const noexcept { return pending_.size(); }
    [[nodiscard]] bool has_pending(core::PairingRequestId request) const;

    static constexpr std::size_t kMaxPending = 8;
    // How often the worker tries to withdraw an approval that is not durable.
    static constexpr int kWithdrawAttempts = 3;

private:
    struct Write;
    static void run_write(Write& write, const TransportIdentity& identity, int retries);
    struct Pending final {
        core::PairingRequestId request{};
        TransportIdentity identity{};
        core::Nanoseconds deadline{};
        std::uint64_t reload_epoch{};
    };

    [[nodiscard]] std::size_t find(core::PairingRequestId request) const;
    void drop_at(std::size_t index);
    [[nodiscard]] bool expired(const Pending& pending) const;

    ApprovedPhoneStore& store_;
    std::shared_ptr<Write> write_; // shared with writer_, which may outlive this object
    std::thread writer_;
    std::optional<ipc::StoreRetraction> withdrawn_;
    const Clock& clock_;
    std::optional<TransportIdentity> candidate_{};
    std::vector<Pending> pending_{};
    std::vector<core::PairingRequestId> invalidated_{};
    std::vector<std::pair<core::PairingRequestId, helper::PeerIdentity>> expired_peers_{};
    std::optional<helper::RevocationV1> revocation_;
    std::optional<core::PhoneId> committed_pairing_;
};

} // namespace aa::trust
