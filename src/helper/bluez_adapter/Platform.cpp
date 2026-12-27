// SPDX-License-Identifier: GPL-3.0-or-later
#include "Platform.hpp"
#include "Startup.hpp"
#include "../crypto_adapter/Crypto.hpp"
#include <algorithm>
#include <iostream>
#include <poll.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

namespace aa::helper {
namespace {
bool mac_valid(const std::string& address) {
    if (address.size() != 17) return false;
    for (std::size_t i = 0; i < address.size(); ++i) {
        const char c = address[i];
        if (i % 3 == 2 ? c != ':' : !((c >= '0' && c <= '9') || (c >= 'A' && c <= 'F'))) return false;
    }
    return true;
}
constexpr auto interfaces = R"(<node>
<interface name="org.bluez.Profile1">
<method name="Release"/>
<method name="NewConnection"><arg type="o" direction="in"/><arg type="h" direction="in"/><arg type="a{sv}" direction="in"/></method>
<method name="RequestDisconnection"><arg type="o" direction="in"/></method>
</interface>
<interface name="org.bluez.Agent1">
<method name="Release"/><method name="Cancel"/>
<method name="RequestAuthorization"><arg type="o" direction="in"/></method>
<method name="AuthorizeService"><arg type="o" direction="in"/><arg type="s" direction="in"/></method>
<method name="RequestConfirmation"><arg type="o" direction="in"/><arg type="u" direction="in"/></method>
<method name="RequestPinCode"><arg type="o" direction="in"/><arg type="s" direction="out"/></method>
<method name="RequestPasskey"><arg type="o" direction="in"/><arg type="u" direction="out"/></method>
<method name="DisplayPinCode"><arg type="o" direction="in"/><arg type="s" direction="in"/></method>
<method name="DisplayPasskey"><arg type="o" direction="in"/><arg type="u" direction="in"/><arg type="q" direction="in"/></method>
</interface></node>)";
}
BluezBackend::Impl::Impl(const std::string& address, Now clock, const std::string& state,
                         std::uint32_t state_owner, bool managed_install,
                         std::chrono::milliseconds hold)
    : now(std::move(clock)), managed_mode(managed_install), profile_requested(!managed_install),
      refuse_hold(hold),
      managed(state, state_owner), pending(state, state_owner, "pending-removals"),
      revoked(state, state_owner, "revoked-bonds"),
      provisional_adoptions(state, state_owner, "provisional-adoptions") {
    context = g_main_context_new();
    g_main_context_push_thread_default(context);
    GError* error = nullptr;
    bus = bluez_adapter::connect_bus(address, context);
    if (bus) {
        g_dbus_connection_set_exit_on_close(bus, FALSE);
        watch_continuity();
        owner_subscription = g_dbus_connection_signal_subscribe(bus, "org.freedesktop.DBus",
            "org.freedesktop.DBus", "NameOwnerChanged", "/org/freedesktop/DBus", "org.bluez",
            G_DBUS_SIGNAL_FLAGS_NONE,
            [](GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar*, GVariant*, gpointer data) {
                auto& self = *static_cast<Impl*>(data);
                self.reset();
                self.owner.clear();
                self.next_check = {};
            }, this, nullptr);
        xml = g_dbus_node_info_new_for_xml(interfaces, &error);
        g_clear_error(&error);
        const GDBusInterfaceVTable vtable{method, nullptr, nullptr, {nullptr}};
        if (xml) {
            profile_export = g_dbus_connection_register_object(bus, kProfilePath, xml->interfaces[0], &vtable, this, nullptr, &error);
            g_clear_error(&error);
            if (!managed_mode) {
                agent_export = g_dbus_connection_register_object(bus, kAgentPath, xml->interfaces[1], &vtable, this, nullptr, &error);
                g_clear_error(&error);
            }
        }
    }
    g_main_context_pop_thread_default(context);
}
BluezBackend::Impl::~Impl() {
    clear_adoption();
    close_window();
    retire_profiles();
    // Only now: a phone let go before its listener closes reconnects right into the closing (#535).
    close_all_refused();
    flush_refused_log();
    if (!managed_mode && agent_registered) {
        if (auto* reply = call("/org/bluez", "org.bluez.AgentManager1", "UnregisterAgent", g_variant_new("(o)", kAgentPath))) g_variant_unref(reply);
    }
    if (bus) {
        if (owner_subscription) g_dbus_connection_signal_unsubscribe(bus, owner_subscription);
        if (removal_subscription) g_dbus_connection_signal_unsubscribe(bus, removal_subscription);
        if (properties_subscription) g_dbus_connection_signal_unsubscribe(bus, properties_subscription);
        if (profile_export) g_dbus_connection_unregister_object(bus, profile_export);
        if (agent_export) g_dbus_connection_unregister_object(bus, agent_export);
        g_dbus_connection_close_sync(bus, nullptr, nullptr);
        g_object_unref(bus);
    }
    while (g_main_context_pending(context)) g_main_context_iteration(context, FALSE);
    if (xml) g_dbus_node_info_unref(xml);
    g_main_context_unref(context);
}
GVariant* BluezBackend::Impl::call(const char* path, const char* interface, const char* member,
                                 GVariant* parameters, const GVariantType* type) {
    if (!bus || owner.empty()) {
        if (parameters) { g_variant_ref_sink(parameters); g_variant_unref(parameters); }
        return nullptr;
    }
    GError* error = nullptr;
    auto* result = g_dbus_connection_call_sync(bus, owner.c_str(), path, interface, member,
        parameters, type, G_DBUS_CALL_FLAGS_NO_AUTO_START, 150, nullptr, &error);
    g_clear_error(&error);
    return result;
}
bool BluezBackend::Impl::current_owner() {
    if (!bus || g_dbus_connection_is_closed(bus)) { reset(); owner.clear(); return false; }
    GError* error = nullptr;
    auto* reply = g_dbus_connection_call_sync(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
        "org.freedesktop.DBus", "GetNameOwner", g_variant_new("(s)", "org.bluez"),
        G_VARIANT_TYPE("(s)"), G_DBUS_CALL_FLAGS_NO_AUTO_START, 100, nullptr, &error);
    if (!reply) {
        // Only NameHasNoOwner proves org.bluez is absent. Timeouts and transport errors are
        // inconclusive: preserve the last verified owner and any registered/profile_unknown hold.
        bool absent = false;
        if (error && g_dbus_error_is_remote_error(error)) {
            if (auto* remote = g_dbus_error_get_remote_error(error)) {
                absent = std::string_view{remote} == "org.freedesktop.DBus.Error.NameHasNoOwner";
                g_free(remote);
            }
        }
        g_clear_error(&error);
        if (absent && !owner.empty()) { reset(); owner.clear(); }
        return false;
    }
    g_clear_error(&error);
    const char* value{};
    g_variant_get(reply, "(&s)", &value);
    std::string current = value ? value : std::string{};
    g_variant_unref(reply);
    if (current != owner) { reset(); owner = current; }
    return !owner.empty();
}
bool BluezBackend::Impl::set(const std::string& adapter, const char* property, GVariant* value) {
    auto* reply = call(adapter.c_str(), "org.freedesktop.DBus.Properties", "Set",
        g_variant_new("(ssv)", "org.bluez.Adapter1", property, value), G_VARIANT_TYPE_UNIT);
    if (!reply) return false;
    g_variant_unref(reply);
    return true;
}
bool BluezBackend::Impl::quiet() {
    if (managed_mode) return true;
    bool ok = true;
    for (const auto& adapter : adapters) {
        ok = set(adapter, "Discoverable", g_variant_new_boolean(FALSE)) && ok;
        ok = set(adapter, "Pairable", g_variant_new_boolean(FALSE)) && ok;
    }
    return ok;
}
void BluezBackend::Impl::clear_adoption() {
    if (!adoption) return;
    const auto identity = adoption->observed.device.identity;
    const auto token = adoption->token;
    const bool was_provisional = adoption->provisional;
    adoption.reset();
    // Never erase a committed ('C') intent; only roll back a provisional ('P') one.
    if (was_provisional && provisional_adoptions.matches(identity, token, bluez_adapter::ProvisionalAdoptions::Phase::provisional)) {
        for (const auto& entry : std::vector<bluez_adapter::ProvisionalAdoptions::Entry>{provisional_adoptions.entries()}) {
            if (entry.peer == identity && entry.token == token &&
                entry.phase == bluez_adapter::ProvisionalAdoptions::Phase::provisional) {
                (void)recover_adoption_entry(entry);
                break;
            }
        }
    }
}
bool BluezBackend::Impl::recover_adoption_entry(const bluez_adapter::ProvisionalAdoptions::Entry& entry) {
    using Phase = bluez_adapter::ProvisionalAdoptions::Phase;
    if (entry.phase == Phase::committed) {
        // Single commit point landed: roll forward idempotently, keeping the 'C' intent until all durable.
        if (!managed.remember(entry.peer)) return false;
        if (!clear_revocation(entry.peer)) return false;
        return provisional_adoptions.forget(entry.peer);
    }
    // Phase::provisional: not committed -> roll back, preserving any prior revocation history.
    if (!managed.forget(entry.peer)) return false;
    if (entry.was_revoked && !revoked.remember(entry.peer, true)) return false;
    return provisional_adoptions.forget(entry.peer);
}
bool BluezBackend::Impl::recover_adoptions(const std::optional<PeerIdentity>& skip_provisional) {
    using Phase = bluez_adapter::ProvisionalAdoptions::Phase;
    bool durable = true;
    for (const auto& entry : std::vector<bluez_adapter::ProvisionalAdoptions::Entry>{provisional_adoptions.entries()}) {
        if (entry.phase == Phase::provisional && skip_provisional == entry.peer) continue;
        durable = recover_adoption_entry(entry) && durable;
    }
    return durable;
}
void BluezBackend::Impl::close_connection() {
    // `connection` is owned here only between socket_fd() and the Bootstrap that takes it
    // (Callbacks.cpp); afterwards it is -1 and the Bootstrap alone owns the socket (#161).
    if (connection >= 0) { (void)::shutdown(connection, SHUT_RDWR); ::close(connection); }
    connection = -1;
    if (bootstrap) { bootstrap->deny(HandoffFailure::eligibility); last_failure = bootstrap->failure(); }
    connected.reset(); handoff_handle = 0;
}
bool BluezBackend::Impl::hold_refusal(const char* device_path, GDBusMethodInvocation* invocation) {
    reap_refused();
    if (!device_path || refused_connections.size() >= kMaxHeldRefusals) return false;
    const std::string_view target{device_path};
    if (std::any_of(refused_connections.begin(), refused_connections.end(),
                    [&](const HeldRefusal& held) { return held.device_path == target; })) {
        return false;
    }
    const int fd = socket_fd(invocation);
    if (fd < 0) return false;
    refused_connections.push_back(HeldRefusal{std::string{target}, fd, now() + refuse_hold});
    return true;
}
void BluezBackend::Impl::reap_refused() {
    if (refused_connections.empty()) return;
    const auto current = now();
    std::erase_if(refused_connections, [current, stopping = stopping](HeldRefusal& held) {
        // While stopping, an open held connection is what makes closing the listener safe (#544).
        bool done = !stopping && current >= held.until;
        if (!done && held.fd >= 0) {
            ::pollfd pfd{held.fd, POLLRDHUP, 0};
            if (::poll(&pfd, 1, 0) > 0 && (pfd.revents & (POLLHUP | POLLERR | POLLNVAL | POLLRDHUP))) {
                done = true;
            }
        }
        if (done) {
            if (held.fd >= 0) { (void)::shutdown(held.fd, SHUT_RDWR); ::close(held.fd); held.fd = -1; }
            return true;
        }
        return false;
    });
}
bool BluezBackend::Impl::close_refused(const char* device_path) {
    if (!device_path) return false;
    const std::string_view target{device_path};
    bool closed = false;
    std::erase_if(refused_connections, [&](HeldRefusal& held) {
        if (held.device_path != target) return false;
        if (held.fd >= 0) { (void)::shutdown(held.fd, SHUT_RDWR); ::close(held.fd); held.fd = -1; }
        closed = true;
        return true;
    });
    return closed;
}
void BluezBackend::Impl::close_all_refused() {
    for (auto& held : refused_connections) {
        if (held.fd >= 0) { (void)::shutdown(held.fd, SHUT_RDWR); ::close(held.fd); held.fd = -1; }
    }
    refused_connections.clear();
}
bool BluezBackend::Impl::no_phone_connecting() {
    std::vector<Device> devices;
    // No event is processed after this list is read, so it is as fresh as the held connections it is compared to.
    if (!inventory(devices)) return false;
    reap_refused();
    // RFCOMM allows one connection per channel on a link, so a phone whose connection is held open
    // here cannot have another one waiting on the listening socket.
    return std::none_of(devices.begin(), devices.end(), [this](const Device& device) {
        return device.connected && std::none_of(refused_connections.begin(), refused_connections.end(),
            [&](const HeldRefusal& held) { return held.device_path == device.path; });
    });
}
void BluezBackend::Impl::retire_profiles() {
    stopping = true;
    // The real clock: `now` may be a fixture's, and this limit must hold.
    const auto limit = Clock::now() + kStopLimit;
    for (;;) {
        (void)current_owner();
        drain_events();
        // A lost BlueZ, a lost bus and Profile1.Release clear both flags: nothing is left to close.
        if (!registered && !profile_unknown) return;
        const bool safe = no_phone_connecting();
        if (safe || Clock::now() >= limit) {
            if (!safe) std::cerr << "system-helper: stop limit reached with a Bluetooth device still linked; "
                                    "unregistering the Android Auto profile anyway\n" << std::flush;
            (void)unregister_profiles();
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
}
void BluezBackend::Impl::flush_refused_log() {
    if (!refused_count) return;
    std::cerr << "system-helper: wireless_refused count=" << refused_count << '\n' << std::flush;
    refused_count = 0;
}
void BluezBackend::Impl::close_admission() {
    park();
    reject_comparison();
    window = {};
    pairing_enabled = false;
    comparison_accepted = false;
    acknowledged = false;
    // A pending comparison was rejected through the agent's reply above. No pairing is ever
    // cancelled or removed (#136): CancelPairing can unpair a just-completed or pre-existing bond.
    // A bond the window made stays in BlueZ, refused (never admitted without a commit).
    if (allowed) {
        std::vector<Device> devices;
        if (!inventory(devices)) devices.clear();
        release_window(devices);
    }
    allowed.reset();
    quiet_pending = !quiet();
}
void BluezBackend::Impl::close_window() { close_connection(); close_admission(); }
void BluezBackend::Impl::reset() {
    clear_adoption();
    park();
    reject_comparison();
    ++owner_epoch;
    close_connection();
    close_all_refused();
    release_window();
    allowed.reset(); window = {}; pairing_enabled = false; comparison_accepted = false; acknowledged = false;
    observations.clear(); adapters.clear(); lost_link.reset();
    registered = false; profile_unknown = false; agent_registered = false;
    bluetooth_grant_active = false;
    if (managed_mode) profile_requested = false;
}
void BluezBackend::Impl::pump() {
    drain_events();
    reap_refused();
    if (adoption && now() >= adoption->expires) clear_adoption();
    if (comparison && now() >= comparison->deadline) close_admission();
    if (now() >= next_check) {
        const bool alive = current_owner();
        if (alive && profile_requested && (!registered || (!managed_mode && !agent_registered))) (void)ensure();
        if (alive && managed_mode && profile_unknown && !registered) {
            std::vector<Device> devices;
            if (inventory(devices) && adapters.size() == 1 && register_profiles()) {
                profile_requested = true;
            }
        }
        if (alive && !managed_mode && quiet_pending) quiet_pending = !quiet();
        if (alive && allowed && now() >= window) {
            close_admission();
        }
        next_check = now() + std::chrono::milliseconds(100);
    }
    std::erase_if(observations, [this](const auto& item) { return now() >= item.second.expires; });
    if (bootstrap && bootstrap->live()) {
        const auto captured = bootstrap;
        const auto handle = handoff_handle;
        captured->tick(now(), snapshots, fence, true);
        if (handoff_handle == handle) last_failure = captured->failure();
    } else if (bootstrap && bootstrap->awaiting_confirmation()) {
        // A completed hand-off nobody confirmed or retired: free the phone's channel (#161).
        (void)bootstrap->expire();
    }
}
bool BluezBackend::Impl::ensure() {
    if (!profile_requested) return false;
    if (!current_owner() || !profile_export || (!managed_mode && !agent_export)) return false;
    if (registered && (managed_mode || agent_registered)) return true;
    std::vector<Device> devices;
    if (!inventory(devices) || adapters.size() != 1) return false;
    if (managed_mode) {
        return register_profiles();
    }
    if ((!pairing_enabled || !allowed) && !quiet()) return false;
    if (!agent_registered) {
        auto* reply = call("/org/bluez", "org.bluez.AgentManager1", "RegisterAgent", g_variant_new("(os)", kAgentPath, "DisplayYesNo"));
        if (!reply) return false;
        g_variant_unref(reply); agent_registered = true;
    }
    auto* reply = call("/org/bluez", "org.bluez.AgentManager1", "RequestDefaultAgent", g_variant_new("(o)", kAgentPath));
    if (!reply) return false;
    g_variant_unref(reply);
    return register_profiles();
}
BluezBackend::BluezBackend(const std::string& address, Now now, const std::string& state,
                           std::uint32_t state_owner, bool managed_mode,
                           std::chrono::milliseconds refuse_hold)
    : impl_(std::make_unique<Impl>(address, std::move(now), state, state_owner, managed_mode, refuse_hold)) {}
BluezBackend::~BluezBackend() = default;
std::string BluezBackend::state_error() const {
    if (!impl_->managed.valid()) return "managed-bonds: " + impl_->managed.reason();
    if (!impl_->pending.valid()) return "pending-removals: " + impl_->pending.reason();
    if (!impl_->revoked.valid()) return "revoked-bonds: " + impl_->revoked.reason();
    return impl_->provisional_adoptions.valid()
               ? std::string{}
               : "provisional-adoptions: " + impl_->provisional_adoptions.reason();
}
bool BluezBackend::available() const {
    return impl_->managed.valid() && impl_->pending.valid() && impl_->revoked.valid() &&
           impl_->provisional_adoptions.valid() &&
           impl_->bus && !g_dbus_connection_is_closed(impl_->bus);
}
core::Result<ObservedPeer> BluezBackend::handoff() {
    if (impl_->bootstrap && impl_->bootstrap->expire()) impl_->last_failure = impl_->bootstrap->failure();
    if (!impl_->bootstrap || (!impl_->bootstrap->live() && !impl_->bootstrap->complete()) || !impl_->connected) return Error{ErrorCode::helper_rejected};
    const auto handle = impl_->handoff_handle;
    const auto captured = *impl_->connected;
    if (!impl_->exact(captured, true)) { impl_->retire(handle, HandoffFailure::eligibility); return Error{ErrorCode::helper_rejected}; }
    if (!handle || impl_->handoff_handle != handle || !impl_->connected) return Error{ErrorCode::helper_rejected};
    if (impl_->bootstrap->expire()) { impl_->last_failure = impl_->bootstrap->failure(); return Error{ErrorCode::helper_rejected}; }
    return ObservedPeer{handle, captured.device.identity};
}
SnapshotDeadline BluezBackend::handoff_deadline() const {
    return impl_->bootstrap ? impl_->bootstrap->deadline() : SnapshotDeadline{impl_->now(), impl_->now};
}
bool BluezBackend::handoff_confirmed() const { return impl_->bootstrap && impl_->bootstrap->confirmed(); }
HandoffFailure BluezBackend::handoff_failure() const { return impl_->last_failure; }
bool BluezBackend::awaiting_link() {
    // The window was closed by its phone's own link loss (Device1.Connected=false): still a
    // missing link until that window would have expired. Read only; the identity stays refused.
    const auto lost = [this] { return impl_->lost_link && impl_->now() < impl_->lost_link->until; };
    if (!impl_->allowed) return lost();
    // Evaluated now (one bounded inventory read), never from a snapshot taken when the window
    // opened: a link infotainment brought up since then is seen. Only an open reconnect window
    // (not an enrolment) with no live bootstrap qualifies. Read only: no Device1 call.
    if (!impl_->allowed || impl_->pairing_enabled || impl_->now() >= impl_->window ||
        (impl_->bootstrap && impl_->bootstrap->live())) return false;
    // exact() drains BlueZ callbacks, which may close or replace the window: work on a copy and
    // claim nothing unless the same observation is still the open window afterwards.
    const auto observed = *impl_->allowed;
    Impl::Device live{};
    if (!impl_->exact(observed, true, &live)) return lost();  // otherwise continuity unknown: no claim
    const auto& now_open = impl_->allowed;
    if (!now_open || now_open->device.path != observed.device.path ||
        now_open->owner_epoch != observed.owner_epoch || now_open->device_epoch != observed.device_epoch ||
        impl_->pairing_enabled || impl_->now() >= impl_->window ||
        (impl_->bootstrap && impl_->bootstrap->live())) return lost();
    return !live.connected;
}
void BluezBackend::fail_handoff(std::uint64_t handle, HandoffFailure reason) { impl_->retire(handle, reason); }
void BluezBackend::snapshot_provider(const SnapshotProvider& provider) { impl_->snapshots = provider; }
void BluezBackend::snapshot_fence(const SnapshotFence& fence) { impl_->fence = fence; }
core::Result<void> BluezBackend::authorize_handoff(std::uint64_t handle, bool allow, bool ready) {
    const auto peer = handoff();
    if (!peer || peer.value().handle != handle) return Error{ErrorCode::helper_rejected};
    if (!allow) {
        impl_->bootstrap->deny(HandoffFailure::denied); impl_->last_failure = HandoffFailure::denied; return {};
    }
    // v2.7: completed confirmation (allow, no listener) revalidates the pinned
    // snapshot like ready authorization, so either success is renewing evidence.
    const bool completed = impl_->bootstrap->complete();
    if ((!ready && !completed) || !impl_->snapshots) {
        impl_->bootstrap->deny(HandoffFailure::eligibility); impl_->last_failure = HandoffFailure::eligibility;
        return Error{ErrorCode::helper_rejected};
    }
    const auto snapshot = impl_->snapshots();
    const auto current = handoff();
    if (!current || current.value().handle != handle) return Error{ErrorCode::helper_rejected};
    if (!snapshot || !impl_->bootstrap->authorize(snapshot.value(), ready || completed, impl_->now())) {
        impl_->retire(handle, HandoffFailure::snapshot);
        return Error{ErrorCode::helper_unavailable};
    }
    // The receiver's completed confirmation (allow, not ready): the hand-off is live over TCP. The
    // RFCOMM socket stays as the phone left it until the hand-off is retired (#161). A repeated
    // ready authorization after completion is no confirmation and leaves the backstop armed.
    if (completed && !ready) impl_->bootstrap->confirm();
    return {};
}
void BluezBackend::tick() { impl_->pump(); }
void BluezBackend::discard(std::uint64_t handle) { impl_->observations.erase(handle); }
void BluezBackend::cleanup() noexcept {
    impl_->clear_adoption();
    impl_->lost_link.reset();
    impl_->observations.clear();
    impl_->close_window();
    if (impl_->managed_mode) {
        // Keep the AA profile registered and refuse per connection (#535):
        // unregistering closes the listening RFCOMM socket and can deadlock
        // kernel 6.8 rfcomm while a phone is connecting.
        impl_->bluetooth_grant_active = false;
    }
}
void BluezBackend::retire_lease() noexcept { impl_->lost_link.reset(); impl_->close_window(); }
BluetoothBaseline BluezBackend::bluetooth_baseline() {
    impl_->drain_events();
    if (impl_->adoption && impl_->now() >= impl_->adoption->expires) impl_->clear_adoption();
    if (!impl_->bus || g_dbus_connection_is_closed(impl_->bus)) return BluetoothBaseline::unavailable;
    if (!impl_->current_owner()) return BluetoothBaseline::unavailable;
    // Ambiguous RegisterProfile/rollback failure is never proven until cleared
    // (UnregisterProfile in standalone, or confirmed BlueZ owner loss).
    if (impl_->profile_unknown) return BluetoothBaseline::unavailable;
    if (impl_->managed_mode) {
        if (impl_->bluetooth_grant_active) return BluetoothBaseline::pending;
        if (impl_->allowed || impl_->connected || impl_->connection >= 0 || impl_->adoption ||
            (impl_->bootstrap && (impl_->bootstrap->live() || impl_->bootstrap->awaiting_confirmation()))) {
            return BluetoothBaseline::pending;
        }
        return BluetoothBaseline::refusing;
    }
    if (impl_->registered || impl_->profile_requested) return BluetoothBaseline::pending;
    if (impl_->allowed || impl_->connected || impl_->connection >= 0 || impl_->adoption ||
        (impl_->bootstrap && (impl_->bootstrap->live() || impl_->bootstrap->awaiting_confirmation()))) {
        return BluetoothBaseline::pending;
    }
    return BluetoothBaseline::clean;
}
core::Result<std::uint64_t> BluezBackend::prepare_adopt(const std::string& sender, Source source,
                                                        const PeerIdentity& peer) {
    auto& s = *impl_;
    if (!s.managed_mode) return Error{ErrorCode::helper_rejected};
    if (!s.reconciled || !s.managed.valid() || !s.pending.valid() || !s.revoked.valid() ||
        !s.provisional_adoptions.valid()) {
        return Error{ErrorCode::helper_unavailable};
    }
    if (!mac_valid(peer.address) || !mac_valid(peer.adapter)) return Error{ErrorCode::helper_rejected};
    s.pump();
    if (s.adoption) return Error{ErrorCode::helper_rejected};
    if (!s.current_owner()) return Error{ErrorCode::helper_unavailable};
    std::vector<Impl::Device> devices;
    if (!s.inventory(devices)) return Error{ErrorCode::helper_unavailable};
    const auto found = std::find_if(devices.begin(), devices.end(), [&](const Impl::Device& device) {
        return device.identity == peer && device.bonded;
    });
    if (found == devices.end()) return Error{ErrorCode::helper_rejected};
    if (s.managed.contains(peer) || s.pending.contains(peer) || s.provisional_adoptions.contains(peer) ||
        std::find(s.refused.begin(), s.refused.end(), peer) != s.refused.end()) {
        return Error{ErrorCode::helper_rejected};
    }
    const auto token = crypto_adapter::random_id();
    if (!token || !token.value()) return Error{ErrorCode::helper_unavailable};
    const auto expires = s.now() + std::chrono::seconds(60);
    Impl::Observation observed{*found, s.owner, expires, s.owner_epoch,
                               s.incarnations[found->path], s.incarnations[found->adapter_path]};
    s.adoption = Impl::PreparedAdoption{sender, source, token.value(), std::move(observed), expires, false};
    return token.value();
}
core::Result<void> BluezBackend::provisional_adopt(const std::string& sender, Source source,
                                                   std::uint64_t token) {
    auto& s = *impl_;
    if (!s.managed_mode) return Error{ErrorCode::helper_rejected};
    s.pump();
    if (!s.adoption || s.adoption->provisional || s.adoption->sender != sender ||
        s.adoption->source != source || s.adoption->token != token || s.now() >= s.adoption->expires) {
        return Error{ErrorCode::helper_rejected};
    }
    const auto observed = s.adoption->observed;
    if (!s.exact(observed, true) || !s.adoption || s.adoption->token != token || s.adoption->provisional ||
        s.now() >= s.adoption->expires) {
        s.clear_adoption();
        return Error{ErrorCode::helper_rejected};
    }
    const bool was_revoked = s.revoked.contains(observed.device.identity);
    if (!s.provisional_adoptions.remember(observed.device.identity, token, was_revoked)) {
        s.adoption.reset();
        return Error{ErrorCode::helper_unavailable};
    }
    s.adoption->provisional = true;
    return {};
}
core::Result<void> BluezBackend::commit_adopt(const std::string& sender, Source source,
                                              std::uint64_t token, std::uint64_t stored_marker) {
    using Phase = bluez_adapter::ProvisionalAdoptions::Phase;
    auto& s = *impl_;
    if (!s.managed_mode) return Error{ErrorCode::helper_rejected};
    s.pump();
    if (!s.adoption || !s.adoption->provisional || s.adoption->sender != sender ||
        s.adoption->source != source || s.adoption->token != token || stored_marker != token ||
        s.now() >= s.adoption->expires) {
        return Error{ErrorCode::helper_rejected};
    }
    const auto observed = s.adoption->observed;
    const auto identity = observed.device.identity;
    if (!s.provisional_adoptions.matches(identity, token, Phase::provisional)) {
        s.clear_adoption();
        return Error{ErrorCode::helper_rejected};
    }
    if (!s.exact(observed, true) || !s.adoption || s.adoption->token != token || !s.adoption->provisional ||
        s.now() >= s.adoption->expires) {
        s.clear_adoption();
        return Error{ErrorCode::helper_rejected};
    }
    // Single durable commit point: flip the intent record from 'P' to 'C' before touching
    // managed-bonds or revoked-bonds. A failure before this completes leaves 'P' on disk
    // (rolls back on abort/reconcile). Once 'C' is durable, any subsequent failure or crash
    // leaves 'C' intact so recovery rolls forward without losing revocation or commit state.
    if (!s.provisional_adoptions.mark_committed(identity, token)) {
        return Error{ErrorCode::helper_unavailable};
    }
    s.adoption.reset();
    for (const auto& entry : std::vector<bluez_adapter::ProvisionalAdoptions::Entry>{s.provisional_adoptions.entries()}) {
        if (entry.peer == identity && entry.token == token && entry.phase == Phase::committed) {
            if (!s.recover_adoption_entry(entry)) return Error{ErrorCode::helper_unavailable};
            return {};
        }
    }
    return Error{ErrorCode::helper_unavailable};
}
core::Result<void> BluezBackend::abort_adopt(const std::string& sender, Source source, std::uint64_t token) {
    auto& s = *impl_;
    if (!s.managed_mode) return Error{ErrorCode::helper_rejected};
    if (s.adoption && s.adoption->sender == sender && s.adoption->source == source &&
        (!token || s.adoption->token == token)) {
        s.clear_adoption();
    }
    return {};
}
core::Result<bool> BluezBackend::adopt_committed(const PeerIdentity& peer) {
    auto& s = *impl_;
    if (!s.managed_mode) return Error{ErrorCode::helper_rejected};
    if (!mac_valid(peer.address) || !mac_valid(peer.adapter)) return Error{ErrorCode::helper_rejected};
    if (!s.managed.valid() || !s.revoked.valid() || !s.provisional_adoptions.valid())
        return Error{ErrorCode::helper_unavailable};
    const std::optional<PeerIdentity> skip =
        s.adoption ? std::optional<PeerIdentity>{s.adoption->observed.device.identity} : std::nullopt;
    for (const auto& entry : std::vector<bluez_adapter::ProvisionalAdoptions::Entry>{s.provisional_adoptions.entries()}) {
        if (entry.peer != peer) continue;
        if (entry.phase == bluez_adapter::ProvisionalAdoptions::Phase::provisional && skip == peer)
            return false;
        if (!s.recover_adoption_entry(entry)) return Error{ErrorCode::helper_unavailable};
    }
    if (s.managed.admitted(peer)) return true;
    if (!s.managed.confirm_durable()) return Error{ErrorCode::helper_unavailable};
    return s.managed.admitted(peer);
}
core::Result<State> BluezBackend::apply(Action action, std::uint32_t channel) {
    if (channel) return Error{ErrorCode::helper_rejected};
    switch (action) {
    case Action::register_profile:
        impl_->profile_requested = true;
        if (impl_->ensure()) {
            impl_->profile_requested = true;
            if (impl_->managed_mode) impl_->bluetooth_grant_active = true;
            return State::active;
        }
        if (impl_->managed_mode) {
            impl_->bluetooth_grant_active = false;
            if (!impl_->registered) impl_->profile_requested = false;
        }
        return Error{ErrorCode::helper_unavailable};
    case Action::close_pairing:
        cleanup();
        return impl_->quiet_pending ? core::Result<State>{Error{ErrorCode::helper_unavailable}} : core::Result<State>{State::inactive};
    case Action::unregister_profile: {
        if (impl_->managed_mode) return Error{ErrorCode::helper_rejected};
        impl_->profile_requested = false;
        cleanup();
        if (!impl_->current_owner()) return Error{ErrorCode::helper_unavailable};
        if (!impl_->unregister_profiles()) return Error{ErrorCode::helper_unavailable};
        return State::inactive;
    }
    case Action::retire_bluetooth: {
        if (!impl_->managed_mode) return Error{ErrorCode::helper_rejected};
        cleanup();
        if (!impl_->current_owner()) return Error{ErrorCode::helper_unavailable};
        if (impl_->profile_unknown && !impl_->registered) {
            std::vector<Impl::Device> devices;
            if (impl_->inventory(devices) && impl_->adapters.size() == 1 && impl_->register_profiles()) {
                impl_->profile_requested = true;
            }
        }
        return State::inactive;
    }
    case Action::profile_status:
        impl_->drain_events();
        if (!impl_->current_owner() || impl_->profile_unknown) return State::unavailable;
        if (impl_->managed_mode) {
            return (impl_->registered && impl_->bluetooth_grant_active) ? State::active : State::inactive;
        }
        return impl_->registered ? State::active : State::inactive;
    default: { UnavailableBackend unavailable; return unavailable.apply(action, channel); }
    }
}
}
