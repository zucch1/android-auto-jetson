// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <aa/helper/BluezBackend.hpp>
#include "ManagedPeers.hpp"
#include <aa/helper/Bootstrap.hpp>
#include <gio/gio.h>
#include <chrono>
#include <map>
#include <optional>
#include <vector>

namespace aa::helper {
inline constexpr auto kAaUuid = "4de17a00-52cb-11e6-bdf4-0800200c9a66";
inline constexpr auto kProfilePath = "/org/custom/AndroidAutoSystemHelper/aa_profile";
inline constexpr auto kHfpUuid = "0000111e-0000-1000-8000-00805f9b34fb";
inline constexpr auto kAgentPath = "/org/custom/AndroidAutoSystemHelper/aa_agent";
struct BluezBackend::Impl {
    using Clock = std::chrono::steady_clock;
    Now now;
    struct Device {
        std::string path, adapter_path;
        PeerIdentity identity;
        bool bonded{};
        bool connected{};  // Device1.Connected: any Bluetooth link (read only, never changed)
    };
    struct Observation {
        Device device; std::string owner; Clock::time_point expires;
        std::uint64_t owner_epoch{}, device_epoch{}, adapter_epoch{};
    };
    GMainContext* context{};
    GDBusConnection* bus{};
    GDBusNodeInfo* xml{};
    guint profile_export{}, agent_export{};
    guint owner_subscription{};
    guint removal_subscription{}, properties_subscription{};
    std::uint64_t owner_epoch{};
    std::map<std::string, std::uint64_t> incarnations;
    std::string owner;
    bool managed_mode{false};
    bool profile_requested{true};
    bool bluetooth_grant_active{false};
    bool registered{}, profile_unknown{}, agent_registered{};
    // Slow per-connection refusal in managed mode (#535): hold refused RFCOMM
    // sockets silently for refuse_hold (default 5 s) so a retrying phone cannot
    // hammer the shared radio, bounded in total and one per device.
    static constexpr std::size_t kMaxHeldRefusals = 4;
    struct HeldRefusal {
        std::string device_path;
        int fd{-1};
        Clock::time_point until{};
    };
    std::chrono::milliseconds refuse_hold{std::chrono::seconds{5}};
    std::vector<HeldRefusal> refused_connections;
    std::uint64_t refused_count{};
    // Set once by the destructor: every new AA connection is then held silently, in both modes, until
    // the profile is unregistered (#544).
    bool stopping{};
    // Closing the listening RFCOMM socket while a phone's connection waits on it deadlocks kernel 6.8.
    // Unregisters as soon as every linked device has its connection held here (or none is linked), and
    // at kStopLimit regardless: the unit's TimeoutStopSec=15 also covers the AP worker's last stop.
    static constexpr std::chrono::seconds kStopLimit{6};
    void retire_profiles();
    bool no_phone_connecting();
    bool hold_refusal(const char* device_path, GDBusMethodInvocation* invocation);
    void reap_refused();
    bool close_refused(const char* device_path);
    void close_all_refused();
    void flush_refused_log();
    std::vector<std::string> adapters;
    std::map<std::uint64_t, Observation> observations;
    // Bond states (docs/enrolment-ordering.md). Admitted: on `managed`, durably synced, and not
    // on `pending`. Provisional: acknowledged in this enrolment (`acknowledged`) with its
    // `pending` entry kept. Revoked: on `revoked` only. The Bluetooth adapter is shared (#136):
    // the helper never removes, cancels or disconnects-to-remove a pairing; every bond it does not
    // admit stays in BlueZ, refused for every Android Auto path.
    bluez_adapter::ManagedPeers managed;
    // Enrolments opened and not yet committed or released: never admitted. Persisted (same file
    // rules as `managed`) so reconciliation can admit an approval whose commit never landed; any
    // other entry is released, its bond kept. The file keeps its legacy name (pending-removals):
    // entries an older helper wrote are read the same way and never lead to a removal.
    bluez_adapter::ManagedPeers pending;
    // Forgotten bonds: refused for every Android Auto path, their BlueZ bond kept (#136). Never
    // admission or acceptance of a new bond.
    bluez_adapter::ManagedPeers revoked;
    // Managed-mode provisional adoptions (docs/resource-handoff.md §4.2): never admitted;
    // dropped on abort or reconciliation so any crash before commit falls back to not adopted.
    bluez_adapter::ProvisionalAdoptions provisional_adoptions;
    struct PreparedAdoption {
        std::string sender;
        Source source;
        std::uint64_t token{};
        Observation observed;
        Clock::time_point expires;
        bool provisional{};
    };
    std::optional<PreparedAdoption> adoption;
    void clear_adoption();
    bool recover_adoption_entry(const bluez_adapter::ProvisionalAdoptions::Entry& entry);
    bool recover_adoptions(const std::optional<PeerIdentity>& skip_provisional = std::nullopt);
    std::optional<Observation> allowed;
    Clock::time_point window{};
    // Diagnostics only (#160): the open reconnect window's phone reported Device1.Connected=false.
    // lost_path() still closes that window and refuses the identity; this note only lets
    // awaiting_link() answer no_bluetooth_link until the closed window's deadline. Grants nothing.
    struct LostLink { std::string path; PeerIdentity identity; Clock::time_point until; };
    std::optional<LostLink> lost_link;
    bool pairing_enabled{};
    struct Comparison {
        PairingComparison value;
        Observation observed;
        Clock::time_point deadline;
        GDBusMethodInvocation* invocation;
    };
    std::optional<Comparison> comparison;
    bool comparison_used{};
    bool comparison_accepted{};
    // The current enrolment's bond was acknowledged (provisional) and awaits the receiver's commit.
    bool acknowledged{};
    // The receiver's trust store is the single authority; these files are its reconciled cache
    // (docs/enrolment-ordering.md). Until the first successful ReconcileBondsV1 of this helper run
    // nothing is admitted, no enrolment opens and no journal entry is released.
    bool reconciled{};
    // Acknowledged (provisional) bonds whose window closed without a commit: the receiver's trust
    // write may already be durable, so only its next reconciliation decides. Never admitted, never
    // released when the window closes. A subset of `pending` in this helper run; empty after a restart, when the
    // whole journal waits for reconciliation instead.
    std::vector<PeerIdentity> awaiting;
    // Managed bonds whose demotion has started but is not yet durably complete: never admitted.
    std::vector<PeerIdentity> refused;
    // Drops the identity's journal entry, if any (best effort: a failed rewrite is retried by the
    // next reconciliation). A bond left in BlueZ is kept, refused, and reported with a redacted address.
    void release(const PeerIdentity&, const std::vector<Device>&);
    // Releases the current window's identity, unless its acknowledged bond is parked in `awaiting`.
    void release_window(const std::vector<Device>& = {});
    // Moves the current window's acknowledged bond to `awaiting` before the window state is cleared.
    void park();
    // Admission authority for services, reconnect and the handoff: reconciled, durably on
    // `managed`, not journalled, not awaiting, not being demoted and not revoked. Retries an unconfirmed
    // directory sync once. `admitted_state` distinguishes inconclusive durability/reconciliation
    // (`helper_unavailable`) from definite absence (`false`).
    core::Result<bool> admitted_state(const PeerIdentity&);
    bool admitted(const PeerIdentity&);
    // The observation PollPeerV1 / PollNamedPeerV1 hand out (Peers.cpp). named: nullptr for none.
    core::Result<ObservedPeer> select(const PeerIdentity* named);
    // Moves a managed bond to `revoked` (history, then out of `managed`). Never owes a removal:
    // on the shared adapter the bond stays in BlueZ, refused (#136). True only once every write is
    // confirmed durable (rename + directory fsync); until then the identity is refused admission,
    // and the next call or reconciliation completes it.
    bool demote(const PeerIdentity&);
    // Durably drops revocation history for an identity whose fresh enrolment reached the committed
    // state (accepted number, acknowledged bond, the receiver's durable approval); nothing else
    // clears it. Opening, rejecting, cancelling or timing out an enrolment never does.
    bool clear_revocation(const PeerIdentity&);
    bool quiet_pending{};
    int connection{-1};
    std::shared_ptr<Bootstrap> bootstrap;
    std::optional<Observation> connected;
    std::uint64_t handoff_handle{};
    SnapshotProvider snapshots;
    SnapshotFence fence;
    HandoffFailure last_failure{HandoffFailure::none};
    Clock::time_point next_check{};
    Impl(const std::string&, Now, const std::string&, std::uint32_t, bool managed_mode,
         std::chrono::milliseconds refuse_hold);
    ~Impl();
    // Bounded at 150 ms.
    GVariant* call(const char*, const char*, const char*, GVariant*, const GVariantType* = nullptr);
    bool current_owner();
    bool ensure();
    bool inventory(std::vector<Device>&);
    bool set(const std::string&, const char*, GVariant*);
    bool quiet();
    void close_connection();
    static int socket_fd(GDBusMethodInvocation*);
    bool register_profiles();
    bool unregister_profiles();
    void close_window();
    void close_admission();
    void reject_comparison();
    void reset();
    void pump();
    bool exact(const Observation&, bool require_bond, Device* live = nullptr);
    bool permitted(const char*, bool pairing);
    std::optional<Observation> consume(std::uint64_t);
    void watch_continuity();
    void drain_events();
    void lost_path(const std::string&);
    void retire(std::uint64_t, HandoffFailure);
    static void method(GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar*,
                       GVariant*, GDBusMethodInvocation*, gpointer);
};
}
