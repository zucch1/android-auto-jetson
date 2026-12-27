// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <aa/helper/Identity.hpp>
#include <aa/helper/ObservedPeer.hpp>
#include <aa/helper/ApSnapshot.hpp>
#include <aa/helper/PairingComparison.hpp>
#include <chrono>
#include <optional>
#include <vector>

namespace aa::helper {
enum class Action : std::uint32_t {
    acquire_ap = 1, open_pairing, release_ap, ap_status, usb_status,
    modem_status, register_profile, unregister_profile, reconnect, close_pairing,
    profile_status, retire_bluetooth
};
// GetBaselineV1 never treats an absent backend or the initial inactive state as proof.
enum class ApBaseline : std::uint64_t { pending, clean, quarantine, unavailable, busy };
// GetBluetoothBaselineV1 (1.9.0; 1.10.0 adds refusing=3): read-only managed Bluetooth proof.
enum class BluetoothBaseline : std::uint64_t { pending, clean, unavailable, refusing };
enum class State : std::uint32_t { inactive, active, unavailable };
// AP channels the helper may operate: non-DFS UNII-1. The exact channel is the
// operator's ap.conf choice; the receiver must request that same channel.
constexpr bool ap_channel_allowed(std::uint32_t channel) {
    return channel == 36 || channel == 40 || channel == 44 || channel == 48;
}
constexpr std::uint32_t ap_frequency_mhz(std::uint32_t channel) { return 5000 + 5 * channel; }
struct Invocation final {
    Action action{};
    std::uint32_t channel{};
    std::uint64_t grant{};
};
struct Source final {
    std::uint64_t generation{};
    std::uint64_t confirmation{};
    friend bool operator==(const Source&, const Source&) = default;
};
struct SnapshotAuthority final {
    Source source;
    std::uint64_t handle;
    std::uint64_t generation;
};
class Backend {
public:
    virtual ApBaseline ap_baseline() { return ApBaseline::unavailable; }
    virtual BluetoothBaseline bluetooth_baseline() { return BluetoothBaseline::unavailable; }
    virtual core::Result<std::uint64_t> prepare_adopt(const std::string&, Source, const PeerIdentity&) {
        return Error{ErrorCode::helper_rejected};
    }
    virtual core::Result<void> provisional_adopt(const std::string&, Source, std::uint64_t) {
        return Error{ErrorCode::helper_rejected};
    }
    virtual core::Result<void> commit_adopt(const std::string&, Source, std::uint64_t, std::uint64_t) {
        return Error{ErrorCode::helper_rejected};
    }
    virtual core::Result<void> abort_adopt(const std::string&, Source, std::uint64_t) {
        return Error{ErrorCode::helper_rejected};
    }
    virtual core::Result<bool> adopt_committed(const PeerIdentity&) {
        return Error{ErrorCode::helper_rejected};
    }
    virtual ~Backend() = default;
    virtual core::Result<State> apply(Action action, std::uint32_t channel) = 0;
    // Internal cleanup uses the stored lease, not authentication of a dead PID.
    virtual void cleanup() noexcept = 0;
    // Retire active lease effects without erasing other sources' pending observations.
    // Backends without observations can use full cleanup.
    virtual void retire_lease() noexcept { cleanup(); }
    virtual void tick() {}
    // Verification only: accepted comparison and an exact bonded snapshot. Records nothing.
    virtual core::Result<bool> bond_confirmed() { return Error{ErrorCode::helper_rejected}; }
    // Marks the verified bond provisional: the receiver's checks passed, its trust write has not
    // happened yet. Records nothing durable; the pending-removal journal entry stays in place.
    virtual core::Result<void> acknowledge_bond() { return Error{ErrorCode::helper_rejected}; }
    // Admits the provisional bond. The receiver calls it only after its durable trust write;
    // a failure leaves the bond unadmitted with its cleanup obligation intact.
    virtual core::Result<void> commit_bond() { return Error{ErrorCode::helper_rejected}; }
    // Makes the helper's bond state match the receiver's approved wireless identities (the single
    // authority), durably and idempotently. Low 32 bits: approved identities left unadmitted;
    // bit 32: an open enrolment window was left to its own outcome (reconcile again later).
    // A backend that keeps no bond state has nothing to reconcile.
    virtual core::Result<std::uint64_t> reconcile_bonds(const std::vector<PeerIdentity>&) { return std::uint64_t{0}; }
    virtual core::Result<PairingComparison> comparison() { return Error{ErrorCode::helper_rejected}; }
    virtual core::Result<void> respond_comparison(ComparisonResponse) { return Error{ErrorCode::helper_rejected}; }
    virtual core::Result<void> revoke(std::uint64_t) { return Error{ErrorCode::helper_unavailable}; }
    virtual core::Result<ObservedPeer> observe() { return Error{ErrorCode::helper_unavailable}; }
    // The one phone the receiver names (1.6.0, #244): observed only while it is listed, bonded and admitted;
    // otherwise the answer is an empty ObservedPeer, apart from every failure.
    // A backend without its own selection observes as usual and answers only for an exact match.
    virtual core::Result<ObservedPeer> observe_named(const PeerIdentity& named) {
        auto observed = observe();
        if (observed && observed.value().identity != named) {
            discard(observed.value().handle);
            return Error{ErrorCode::helper_rejected};
        }
        return observed;
    }
    virtual core::Result<State> authorize(std::uint64_t) { return Error{ErrorCode::helper_unavailable}; }
    virtual core::Result<State> reconnect_peer(std::uint64_t) { return Error{ErrorCode::helper_unavailable}; }
    virtual core::Result<void> revoke_peer(const PeerIdentity&) { return Error{ErrorCode::helper_unavailable}; }
    virtual void discard(std::uint64_t) {}
    virtual core::Result<ObservedPeer> handoff() { return Error{ErrorCode::helper_rejected}; }
    virtual HandoffFailure handoff_failure() const { return HandoffFailure::none; }
    // Read-only, evaluated when asked: an open reconnect window has no live bootstrap and its
    // phone has no Bluetooth link (Device1.Connected false). Grants nothing.
    virtual bool awaiting_link() { return false; }
    virtual void fail_handoff(std::uint64_t, HandoffFailure) {}
    virtual core::Result<void> authorize_handoff(std::uint64_t, bool, bool) { return Error{ErrorCode::helper_rejected}; }
    virtual void snapshot_provider(const SnapshotProvider&) {}
    virtual void snapshot_fence(const SnapshotFence&) {}
    virtual core::Result<ApSnapshot> ap_snapshot() { return Error{ErrorCode::helper_unavailable}; }
    virtual core::Result<ApSnapshot> ap_snapshot(const SnapshotDeadline&) { return ap_snapshot(); }
    virtual SnapshotDeadline handoff_deadline() const { return {}; }
    // The receiver confirmed the completed hand-off: nothing more is sent to the phone, and the
    // confirmation validated the pinned snapshot with no deadline.
    virtual bool handoff_confirmed() const { return false; }
    virtual bool snapshot_current(std::uint64_t) { return false; }
    virtual bool with_snapshot(std::uint64_t, const std::function<void()>&) { return false; }
    // Replace the current activation's credentials with a new activation.
    virtual void rekey(std::uint64_t) {}
};
class UnavailableBackend final : public Backend {
public:
    core::Result<State> apply(Action action, std::uint32_t channel) override;
    void cleanup() noexcept override {}
};
class SystemHelper final {
public:
    using Time = std::chrono::steady_clock::time_point;
    static constexpr std::size_t kMaxPending = 16;
    static constexpr std::size_t kMaxHistory = 4096;
    static constexpr auto kGrantLifetime = std::chrono::seconds(5);
    SystemHelper(IdentityLookup& identities, Backend& backend)
        : identities_(identities), backend_(backend) {
        backend_.snapshot_provider([this]() -> core::Result<ApSnapshot> {
            if (!receiver_ || !handoff_binding_) return Error{ErrorCode::helper_rejected};
            return ap_credentials(receiver_->unique_name, handoff_binding_->source, handoff_binding_->handle);
        });
        backend_.snapshot_fence([this](std::uint64_t epoch, const std::function<void()>& send) {
            if (!receiver_ || !handoff_binding_) return false;
            return transmit_snapshot(receiver_->unique_name, {handoff_binding_->source, handoff_binding_->handle, epoch}, send);
        });
    }
    ~SystemHelper() { backend_.snapshot_provider({}); backend_.snapshot_fence({}); }
    core::Result<std::uint64_t> issue(const std::string& sender, Source source,
                                      Action action, std::uint32_t channel, Time now);
    core::Result<ApBaseline> baseline(const std::string& sender, Time now);
    core::Result<BluetoothBaseline> bluetooth_baseline(const std::string& sender);
    core::Result<std::uint64_t> prepare_adopt(const std::string& sender, Source source, const PeerIdentity& peer);
    core::Result<void> provisional_adopt(const std::string& sender, Source source, std::uint64_t token);
    core::Result<void> commit_adopt(const std::string& sender, Source source, std::uint64_t token, std::uint64_t stored_marker);
    core::Result<void> abort_adopt(const std::string& sender, Source source, std::uint64_t token);
    core::Result<bool> adopt_committed(const std::string& sender, const PeerIdentity& peer);
    core::Result<State> execute(const std::string& sender, Invocation invocation, Time now);
    core::Result<void> invalidate(const std::string& sender, Source source);
    core::Result<void> revoke(const std::string& sender, std::uint64_t phone);
    core::Result<ObservedPeer> observe(const std::string& sender);
    core::Result<ObservedPeer> observe_named(const std::string& sender, const PeerIdentity&);
    core::Result<void> bind(const std::string& sender, Source source, std::uint64_t handle);
    core::Result<bool> bond_confirmed(const std::string&, Source);
    core::Result<void> acknowledge_bond(const std::string&, Source);
    core::Result<void> commit_bond(const std::string&, Source);
    static constexpr std::size_t kMaxApprovedBonds = 256;
    core::Result<std::uint64_t> reconcile_bonds(const std::string&, const std::vector<PeerIdentity>&);
    core::Result<PairingComparison> comparison(const std::string&, Source);
    core::Result<void> respond_comparison(const std::string&, Source, ComparisonResponse);
    core::Result<State> reconnect_peer(const std::string& sender, std::uint64_t handle);
    core::Result<void> revoke_peer(const std::string& sender, const PeerIdentity& identity);
    core::Result<ObservedPeer> poll_handoff(const std::string&, Source);
    // GetBootstrapWaitV1: the same sender and lease/source checks as poll_handoff(), then the
    // read-only wait reason. A refused source learns nothing.
    core::Result<BootstrapWait> bootstrap_wait(const std::string&, Source);
    core::Result<ApSnapshot> ap_credentials(const std::string&, Source, std::uint64_t);
    // For a D-Bus reply only: the caller must release it through transmit_snapshot(). For a
    // confirmed hand-off this is the pinned snapshot, unchecked: that fence checks it (#481).
    core::Result<ApSnapshot> reply_credentials(const std::string&, Source, std::uint64_t);
    core::Result<void> authorize_handoff(const std::string&, Source, std::uint64_t, bool allow, bool ready);
    HandoffFailure handoff_failure(const std::string& sender) {
        return authenticate(sender) ? backend_.handoff_failure() : HandoffFailure::none;
    }
    bool transmit_snapshot(const std::string&, SnapshotAuthority, const std::function<void()>&);
    SnapshotDeadline snapshot_deadline() const { return backend_.handoff_deadline(); }
    void tick(Time now);
    void platform_tick() {
        backend_.tick();
        if (backend_.handoff_failure() != HandoffFailure::none) { handoff_binding_.reset(); handoff_snapshot_.reset(); }
    }
    void bus_lost() noexcept;
    std::size_t pending() const noexcept { return grants_.size(); }
private:
    struct Grant {
        std::uint64_t id;
        Source source;
        Action action;
        std::uint32_t channel;
        Time expires;
    };
    struct Issued {
        std::uint64_t id;
        std::string receiver;
        Source source;
        Action action;
    };
    core::Result<void> authenticate(const std::string& sender, bool startup_probe = false);
    void expire(Time now);
    core::Result<ObservedPeer> only_unbound(core::Result<ObservedPeer> observed);
    IdentityLookup& identities_;
    Backend& backend_;
    std::optional<ReceiverIdentity> receiver_;
    std::vector<Grant> grants_;
    std::vector<Issued> history_;
    std::optional<Source> lease_;
    struct Binding { Source source; std::uint64_t handle; };
    std::vector<Binding> bindings_;
    std::vector<ObservedPeer> unbound_; // observed, not bound or used yet (#244)
    std::optional<Binding> handoff_binding_;
    std::optional<ApSnapshot> handoff_snapshot_;
    // An activation's credentials are released over RFCOMM to one phone only.
    struct ActivationOwner { std::uint64_t generation; PeerIdentity peer; };
    std::optional<ActivationOwner> activation_owner_;
    bool owned_by_other(std::uint64_t generation, const PeerIdentity& peer) const {
        return activation_owner_ && activation_owner_->generation == generation && activation_owner_->peer != peer;
    }
    void rebind(std::uint64_t handle, std::uint64_t generation);
    bool handoff_owned(const std::string&, Source, std::uint64_t);
    bool handoff_bound(Source, std::uint64_t);
    std::optional<PeerIdentity> bound_peer(Source, std::uint64_t);
    core::Result<ApSnapshot> validated_snapshot(Source, std::uint64_t);
    void retire_handoff(std::uint64_t, HandoffFailure);
};
} // namespace aa::helper
