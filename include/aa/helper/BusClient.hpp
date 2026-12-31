// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <aa/helper/Confirmation.hpp>
#include <aa/helper/HelperClient.hpp>
#include <aa/helper/SystemHelper.hpp>
#include <aa/trust/Store.hpp>
#include <memory>

namespace aa::helper {
// Confirmation and HelperClient operations may share an instance across threads;
// complete transactions (including local grants and cancellation) are serialized.
// The store remains session-thread-owned: reconnect must run on its owner thread,
// as must all external store access/mutation. This mutex does not protect the store.
// call/confirmed/status/reconnect budgets include waiting for transaction ownership.
// Void invalidations wait for ownership, then allow 500ms for remote cleanup.
// Destruction requires all callers to have finished.
class BusClient final : public HelperClient, public Confirmation {
public:
    static core::Result<std::unique_ptr<BusClient>> system(trust::ApprovedPhoneStore& store);
    static core::Result<std::unique_ptr<BusClient>> private_bus(const std::string& address,
                                                               trust::ApprovedPhoneStore& store);
    // Host-only private-bus fixtures can explicitly trust this process's UID.
    // system() and private_bus() always require a root-owned helper.
    static core::Result<std::unique_ptr<BusClient>> private_bus_for_test(const std::string& address,
                                                                       trust::ApprovedPhoneStore& store);
    ~BusClient() override;
    core::Result<Response> call(const Request&, core::Milliseconds, core::CancellationToken) override;
    core::Result<ApBaseline> ap_baseline();
    core::Result<BluetoothBaseline> bluetooth_baseline();
    core::Result<State> register_profile();
    core::Result<State> unregister_profile();
    core::Result<State> retire_bluetooth();
    std::string helper_owner() const;
    // Nonblocking invalidation for both managed baseline pollers. Another
    // transaction (including bond reconciliation) can adopt a new owner.
    std::uint64_t owner_generation() const noexcept;
    core::Result<void> release_ap(Source source);
    core::Result<State> status(Action action);
    [[nodiscard]] bool connected() const;
    core::Result<State> reconnect(const trust::TransportIdentity& identity);
    // reconnect(identity) names the phone (PollNamedPeerV1, 1.6.0; with a 1.5 helper, PollPeerV1
    // and the answer is compared with it). reconnect_observed() takes the phone the
    // helper observes unnamed (PollPeerV1, standalone use; docs/system-helper.md "Peer selection"),
    // provided the store approves it as a wireless identity. Returns the admitted identity.
    core::Result<trust::TransportIdentity> reconnect_observed();
    core::Result<State> acquire_ap(Source source, std::uint32_t channel = 36);
    core::Result<ObservedPeer> poll_bootstrap(Source, HandoffFailure&);
    // GetBootstrapWaitV1 (1.5.0). A 1.4 helper rejects the unknown member: callers treat any
    // error as "unknown" and keep the 1.4 behaviour.
    core::Result<BootstrapWait> bootstrap_wait(Source);
    core::Result<void> authorize_bootstrap(Source, std::uint64_t handle, bool allow, bool listener_ready);
    core::Result<ApSnapshot> get_ap_credentials(Source, std::uint64_t handle);
    core::Result<void> confirmed(core::ConsumerId, core::PairingRequestId) override;
    bool requires_comparison() const override { return true; }
    core::Result<bool> bond_confirmed(core::ConsumerId, core::PairingRequestId) override;
    core::Result<void> bond_acknowledged(core::ConsumerId, core::PairingRequestId) override;
    core::Result<void> bond_committed(core::ConsumerId, core::PairingRequestId) override;
    bool reconciles() const override { return true; }
    // Must run on the store owner thread (it may be called with the store's own approvals).
    core::Result<std::uint64_t> reconcile_bonds(const std::vector<PeerIdentity>&, bool force) override;
    // The store's approved wireless identities, the set every reconciliation sends.
    static core::Result<std::vector<PeerIdentity>> approved_bonds(const trust::ApprovedPhoneStore&);
    core::Result<PairingComparison> comparison(core::ConsumerId, core::PairingRequestId) override;
    core::Result<void> respond_comparison(core::ConsumerId, core::PairingRequestId, ComparisonResponse) override;
    core::Result<void> cancel(core::ConsumerId, core::PairingRequestId) override;
    void teardown(core::ConsumerId) override;
    RevocationAttempt forgotten_v1(const RevocationV1&, const RevocationProgress&) override;
    // Observes and binds an enrolment's peer; refuses a phone that is already approved and admitted
    // (#244). Must run on the store owner thread.
    core::Result<std::optional<PeerIdentity>> prepare(core::ConsumerId, core::PairingRequestId) override;
    core::Result<std::uint64_t> prepare_adopt(core::ConsumerId, core::PairingRequestId, const PeerIdentity&) override;
    core::Result<void> provisional_adopt(core::ConsumerId, core::PairingRequestId, std::uint64_t) override;
    core::Result<void> commit_adopt(core::ConsumerId, core::PairingRequestId, std::uint64_t, std::uint64_t) override;
    core::Result<void> abort_adopt(core::ConsumerId, core::PairingRequestId, std::uint64_t) override;
    core::Result<bool> adopt_committed(const PeerIdentity&) override;
private:
    struct Impl;
    explicit BusClient(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};
}
