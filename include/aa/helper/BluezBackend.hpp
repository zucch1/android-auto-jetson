// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <aa/helper/SystemHelper.hpp>
#include <memory>
#include <string>

namespace aa::helper {
class BluezBackend final : public Backend {
public:
    using Now = std::function<std::chrono::steady_clock::time_point()>;
    explicit BluezBackend(const std::string& bus_address, Now now = std::chrono::steady_clock::now,
                          const std::string& state_directory = "/var/lib/aa-system-helper",
                          std::uint32_t state_owner = 0, bool managed_mode = false,
                          std::chrono::milliseconds refuse_hold = std::chrono::seconds{5});
    ~BluezBackend() override;
    bool available() const;
    core::Result<bool> bond_confirmed() override;
    core::Result<void> acknowledge_bond() override;
    core::Result<void> commit_bond() override;
    core::Result<std::uint64_t> reconcile_bonds(const std::vector<PeerIdentity>&) override;
    core::Result<PairingComparison> comparison() override;
    core::Result<void> respond_comparison(ComparisonResponse) override;
    // Why persistent managed-bond state was rejected at startup; empty when it loaded.
    std::string state_error() const;
    BluetoothBaseline bluetooth_baseline() override;
    core::Result<std::uint64_t> prepare_adopt(const std::string&, Source, const PeerIdentity&) override;
    core::Result<void> provisional_adopt(const std::string&, Source, std::uint64_t) override;
    core::Result<void> commit_adopt(const std::string&, Source, std::uint64_t, std::uint64_t) override;
    core::Result<void> abort_adopt(const std::string&, Source, std::uint64_t) override;
    core::Result<bool> adopt_committed(const PeerIdentity&) override;
    core::Result<State> apply(Action, std::uint32_t) override;
    core::Result<ObservedPeer> observe() override;
    core::Result<ObservedPeer> observe_named(const PeerIdentity&) override;
    core::Result<State> authorize(std::uint64_t) override;
    core::Result<State> reconnect_peer(std::uint64_t) override;
    core::Result<void> revoke_peer(const PeerIdentity&) override;
    void discard(std::uint64_t) override;
    void cleanup() noexcept override;
    void retire_lease() noexcept override;
    void tick() override;
    core::Result<ObservedPeer> handoff() override;
    SnapshotDeadline handoff_deadline() const override;
    bool handoff_confirmed() const override;
    HandoffFailure handoff_failure() const override;
    bool awaiting_link() override;
    void fail_handoff(std::uint64_t, HandoffFailure) override;
    core::Result<void> authorize_handoff(std::uint64_t, bool, bool) override;
    void snapshot_provider(const SnapshotProvider&) override;
    void snapshot_fence(const SnapshotFence&) override;
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
}
