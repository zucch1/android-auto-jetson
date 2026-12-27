// SPDX-License-Identifier: GPL-3.0-or-later
#include "Platform.hpp"
#include "../RevocationLog.hpp"
#include "../crypto_adapter/Crypto.hpp"
#include <algorithm>
#include <iostream>

namespace aa::helper {
namespace {
bool address_valid(const std::string& address) {
    if (address.size() != 17) return false;
    for (std::size_t i = 0; i < address.size(); ++i) {
        const char c = address[i];
        if (i % 3 == 2 ? c != ':' : !((c >= '0' && c <= '9') || (c >= 'A' && c <= 'F'))) return false;
    }
    return true;
}
}
bool BluezBackend::Impl::inventory(std::vector<Device>& devices) {
    auto* reply = call("/", "org.freedesktop.DBus.ObjectManager", "GetManagedObjects", nullptr,
                       G_VARIANT_TYPE("(a{oa{sa{sv}}})"));
    if (!reply) return false;
    if (g_variant_get_size(reply) > std::size_t{1024} * 1024) { g_variant_unref(reply); return false; }
    auto* objects = g_variant_get_child_value(reply, 0);
    std::map<std::string, std::string> adapter_ids;
    GVariantIter iter;
    g_variant_iter_init(&iter, objects);
    const char* path{};
    GVariant* interfaces{};
    while (g_variant_iter_next(&iter, "{&o@a{sa{sv}}}", &path, &interfaces)) {
        auto* props = g_variant_lookup_value(interfaces, "org.bluez.Adapter1", G_VARIANT_TYPE_VARDICT);
        if (props) {
            const char* address{};
            if (g_variant_lookup(props, "Address", "&s", &address) && address_valid(address)) adapter_ids.emplace(path, address);
            g_variant_unref(props);
        }
        props = g_variant_lookup_value(interfaces, "org.bluez.Device1", G_VARIANT_TYPE_VARDICT);
        if (props) {
            const char *address{}, *adapter{}, *type{};
            gboolean paired = FALSE;
            gboolean bonded = FALSE;
            gboolean connected = FALSE;
            (void)g_variant_lookup(props, "Bonded", "b", &bonded);
            (void)g_variant_lookup(props, "Connected", "b", &connected);
            if (g_variant_lookup(props, "Address", "&s", &address) && address_valid(address) &&
                g_variant_lookup(props, "AddressType", "&s", &type) && std::string_view{type} == "public" &&
                g_variant_lookup(props, "Adapter", "&o", &adapter) &&
                g_variant_lookup(props, "Paired", "b", &paired)) {
                // Never truncated: a device left out could be the second connected phone that makes
                // a choice ambiguous, or an approved bond. The reply size above bounds the list.
                devices.push_back({path, adapter, {address, {}}, paired != FALSE && bonded != FALSE, connected != FALSE});
            }
            g_variant_unref(props);
        }
        g_variant_unref(interfaces);
    }
    if (adapter_ids.size() != 1) {
        g_variant_unref(objects); g_variant_unref(reply); return false;
    }
    adapters.clear();
    for (const auto& [adapter, id] : adapter_ids) { (void)id; adapters.push_back(adapter); }
    for (auto& device : devices) {
        const auto adapter = adapter_ids.find(device.adapter_path);
        if (adapter != adapter_ids.end()) device.identity.adapter = adapter->second;
    }
    std::erase_if(devices, [](const Device& device) { return device.identity.adapter.empty(); });
    g_variant_unref(objects); g_variant_unref(reply);
    return true;
}
bool BluezBackend::Impl::exact(const Observation& observed, bool require_bonded, Device* live) {
    drain_events();
    const auto current = [&] {
        return observed.owner == owner && observed.owner_epoch == owner_epoch &&
            observed.device_epoch == incarnations[observed.device.path] &&
            observed.adapter_epoch == incarnations[observed.device.adapter_path];
    };
    if (!current_owner() || !current()) return false;
    std::vector<Device> devices;
    if (!inventory(devices)) return false;
    drain_events();
    if (!current_owner() || !current()) return false;
    const auto found = std::find_if(devices.begin(), devices.end(), [&](const Device& device) {
        return device.path == observed.device.path && device.adapter_path == observed.device.adapter_path &&
               device.identity == observed.device.identity && (!require_bonded || device.bonded);
    });
    if (found == devices.end()) return false;
    if (live) *live = *found;
    return true;
}
std::optional<BluezBackend::Impl::Observation> BluezBackend::Impl::consume(std::uint64_t handle) {
    if (!ensure()) return std::nullopt;
    const auto found = observations.find(handle);
    if (found == observations.end()) return std::nullopt;
    auto observed = found->second;
    observations.erase(found);
    if (now() >= observed.expires || !exact(observed, false)) return std::nullopt;
    return observed;
}
// Which listed device an observation names (#244). BlueZ keeps every bond listed, in range or not,
// and the adapter is shared with infotainment (#136), so the inventory is not the candidate set:
// - reconnect candidates: bonded and admitted by this helper (approved by the receiver, durable,
//   not revoked, not journalled); among them, the connected ones (Device1.Connected);
// - enrolment candidates: every device that is neither managed nor journalled. A new phone cannot
//   be told apart from an unrelated or stale device (both are just public-address devices the
//   helper has never admitted), so all of them count; revoked bonds count too (re-enrolment).
// Exactly one connected reconnect candidate wins. Two or more connected ones are refused rather
// than ordered: nothing on the bus says which phone the owner means, and a guess would hand the
// Wi-Fi credentials to the other one. With none connected, exactly one enrolment candidate is
// observed (reconnect then refuses it: not admitted), else exactly one reconnect candidate with
// no enrolment candidate (a window before HFP comes up, #160), else a lone listed device (the
// pre-#244 rule; later checks refuse it when it is journalled or unreconciled). Anything else is
// refused. The decision table is in docs/system-helper.md ("Peer selection"). This unnamed rule is
// for standalone use; a named phone (observe_named(named)) is observed alone, connected or not, and
// only while it is admitted.
// Every later check (exact(): path, adapter, identity, epochs; admitted(); revoked history) still
// runs against the live inventory at use, so a device replaced, re-bonded or gone in between fails.
core::Result<ObservedPeer> BluezBackend::Impl::select(const PeerIdentity* named) {
    if (!ensure()) return Error{ErrorCode::helper_unavailable};
    std::vector<Device> devices;
    if (!inventory(devices)) return Error{ErrorCode::helper_unavailable};
    if (observations.size() >= 16) return Error{ErrorCode::helper_rejected};
    const Device* chosen{};
    const char* refusal{};
    if (named) {
        if (!reconciled || !managed.valid() || !pending.valid() || !revoked.valid() ||
            !provisional_adoptions.valid()) {
            return Error{ErrorCode::helper_unavailable};
        }
        for (const auto& device : devices) {
            if (device.identity == *named && device.bonded) {
                const auto state = admitted_state(device.identity);
                if (!state) return state.error();
                if (state.value()) chosen = &device;
            }
        }
        if (!chosen) refusal = "the named phone is not a listed, bonded, admitted phone";
    } else {
        std::vector<const Device*> connected, approved, enrolment;
        for (const auto& device : devices) {
            if (device.bonded && admitted(device.identity)) {
                approved.push_back(&device);
                if (device.connected) connected.push_back(&device);
            } else if (!managed.contains(device.identity) && !pending.contains(device.identity)) {
                enrolment.push_back(&device);
            }
        }
        if (connected.size() == 1) chosen = connected.front();
        else if (connected.size() > 1) refusal = "two or more approved phones are connected; name one";
        else if (enrolment.size() == 1) chosen = enrolment.front();
        else if (enrolment.size() > 1) refusal = "two or more unadmitted devices are listed; enrolment cannot tell them apart";
        else if (approved.size() == 1) chosen = approved.front();
        // A lone listed device is observed as before #244 (a journalled or not yet reconciled bond):
        // reconnect and enrolment then refuse it with their own checks.
        else if (approved.empty() && devices.size() == 1) chosen = &devices.front();
        else refusal = devices.empty() ? "no eligible device is listed"
                     : approved.empty() ? "the listed devices are unreconciled or mid-enrolment"
                                        : "two or more approved phones are bonded and none is connected";
    }
    if (!chosen) {
        std::cerr << "system-helper: no phone observed: " << refusal << '\n';
        // By name this is an answer, not a failure: no handle, no identity (BusClient::admits()).
        if (named) return ObservedPeer{};
        return Error{ErrorCode::helper_rejected};
    }
    const auto id = crypto_adapter::random_id();
    if (!id || !id.value() || observations.contains(id.value())) return Error{ErrorCode::helper_rejected};
    observations.emplace(id.value(), Observation{*chosen, owner, now() + std::chrono::seconds(60), owner_epoch,
        incarnations[chosen->path], incarnations[chosen->adapter_path]});
    return ObservedPeer{id.value(), chosen->identity};
}
core::Result<ObservedPeer> BluezBackend::observe() {
    if (impl_->managed_mode) return Error{ErrorCode::helper_rejected};
    return impl_->select(nullptr);
}
core::Result<ObservedPeer> BluezBackend::observe_named(const PeerIdentity& named) {
    if (!address_valid(named.address) || !address_valid(named.adapter)) return Error{ErrorCode::helper_rejected};
    if (impl_->managed_mode && !impl_->bluetooth_grant_active) return Error{ErrorCode::helper_rejected};
    return impl_->select(&named);
}
core::Result<State> BluezBackend::authorize(std::uint64_t handle) {
    if (impl_->managed_mode) return Error{ErrorCode::helper_rejected};
    const auto observed = impl_->consume(handle);
    if (!observed || impl_->allowed) return Error{ErrorCode::helper_rejected};
    // A currently managed identity is enrolled already (it reconnects); it must be forgotten
    // (demoted to revoked) before a new enrolment, whose release would otherwise apply to it.
    // No enrolment opens before this helper run's first reconciliation: until the receiver has
    // answered, the journal may hold an approved bond whose commit never landed.
    if (!impl_->reconciled) return Error{ErrorCode::helper_unavailable};
    if (!impl_->pending.valid() || !impl_->revoked.valid() || impl_->pending.peers().size() >= 256 ||
        impl_->pending.contains(observed->device.identity) || impl_->managed.contains(observed->device.identity))
        return Error{ErrorCode::helper_rejected};
    // Durably note the enrolment before any window opens: until its commit it is never admitted,
    // and after a restart the receiver's reconciliation decides (an approval whose commit never
    // landed is admitted; anything else is released, its bond kept). A failed write refuses it.
    if (!impl_->pending.remember(observed->device.identity)) return Error{ErrorCode::helper_unavailable};
    // Revocation history stays: only this enrolment's commit (or reconciliation of its approval
    // after an acknowledgement) clears it, so a window that closes without acceptance cannot turn a
    // resurrected or stale approval into an admission.
    std::erase(impl_->awaiting, observed->device.identity);
    impl_->lost_link.reset();  // an enrolment window is not the lost reconnect window
    impl_->allowed = *observed;
    impl_->pairing_enabled = true;
    impl_->comparison_used = false;
    impl_->comparison_accepted = false;
    impl_->acknowledged = false;
    impl_->window = impl_->now() + std::chrono::seconds(60);
    if (!impl_->set(observed->device.adapter_path, "PairableTimeout", g_variant_new_uint32(60)) ||
        !impl_->set(observed->device.adapter_path, "DiscoverableTimeout", g_variant_new_uint32(60)) ||
        !impl_->set(observed->device.adapter_path, "Pairable", g_variant_new_boolean(TRUE)) ||
        !impl_->set(observed->device.adapter_path, "Discoverable", g_variant_new_boolean(TRUE)) ||
        !impl_->current_owner() || !impl_->allowed) {
        impl_->close_window(); return Error{ErrorCode::helper_unavailable};
    }
    return State::active;
}
core::Result<State> BluezBackend::reconnect_peer(std::uint64_t handle) {
    if (impl_->managed_mode && !impl_->bluetooth_grant_active) return Error{ErrorCode::helper_rejected};
    const auto observed = impl_->consume(handle);
    // Only a bond this helper itself durably admitted may reconnect: a reconnect
    // never creates revocation authority for a bond the helper did not create.
    // Already-admitted bonds need no write or fsync, so they keep working when
    // persistence later fails; if durability is still unconfirmed, retry the
    // directory fsync once before refusing.
    Impl::Device live{};
    if (!observed || !impl_->exact(*observed, true, &live) || !impl_->admitted(observed->device.identity))
        return Error{ErrorCode::helper_rejected};
    const auto& identity = observed->device.identity;
    // Reconnect can arrive between platform ticks, after the bootstrap's backstop.
    if (impl_->bootstrap) (void)impl_->bootstrap->expire();
    // A retry for the phone whose window is still open changes nothing: the window is opened
    // at most once per 60 s, and a bootstrap in progress keeps running (#161).
    if (impl_->allowed && impl_->allowed->device.identity == identity && !impl_->pairing_enabled &&
        impl_->now() < impl_->window) {
        if (impl_->managed_mode) {
            impl_->close_all_refused();
            impl_->flush_refused_log();
        }
        // Only a bootstrap still in progress is kept, as in the lapsed-window path below. A dead
        // exchange's outcome is not reported again in this attempt; a completion whose backstop
        // fired, or a confirmed one, is aborted (DISC if its socket is still held) and cleared,
        // so SystemHelper resets its binding, snapshot and lease (#169 review).
        if (impl_->bootstrap && !impl_->bootstrap->live() && !impl_->bootstrap->awaiting_confirmation()) {
            impl_->close_connection();
            impl_->bootstrap.reset();
            impl_->last_failure = HandoffFailure::none;
        }
        return State::active;
    }
    // A lapsed window reopens; this phone's bootstrap (running, or completed and awaiting the
    // receiver's confirmation) survives it. Any other phone's bootstrap is aborted, which
    // shuts its RFCOMM channel down so that phone can retry. A confirmed hand-off is neither,
    // so it is aborted here too; Runtime never reconnects during a session (admit() runs only
    // without one), so that case is unreachable from the receiver.
    if (impl_->bootstrap && impl_->connected && impl_->connected->device.identity == identity &&
        (impl_->bootstrap->live() || impl_->bootstrap->awaiting_confirmation()))
        impl_->close_admission();
    else
        impl_->close_window();
    // A fresh window starts without the previous exchange's outcome: PollBootstrapV1 reports a
    // failure of this window's bootstrap only. A previous exchange that is not kept above was
    // denied, so the retained object is dead (handoff() would otherwise re-read its failure).
    if (impl_->bootstrap && !impl_->bootstrap->live() && !impl_->bootstrap->complete()) impl_->bootstrap.reset();
    impl_->last_failure = HandoffFailure::none;
    impl_->lost_link.reset();
    if (impl_->managed_mode) {
        impl_->close_all_refused();
        impl_->flush_refused_log();
    }
    impl_->allowed = *observed;
    impl_->window = impl_->now() + std::chrono::seconds(60);
    // The AA profile is a server: the bonded phone initiates RFCOMM, and its Android Auto does
    // so only over a live Bluetooth link. The helper never pages the phone or touches HFP:
    // infotainment owns that link (#160). No generic Device1.Connect or ConnectProfile is used.
    if (!live.connected)
        std::cerr << "system-helper: reconnect window open with no Bluetooth link to the phone; "
                     "waiting for HFP (owned by infotainment)\n";
    return State::active;
}
core::Result<void> BluezBackend::revoke_peer(const PeerIdentity& identity) {
    // Authority: an admitted bond, a revoked (historical) one, or an open enrolment's journal entry
    // (unaccepted or provisional; the receiver retires it after a failed write or commit). Without
    // it nothing is touched. The Bluetooth adapter is shared (docs/enrolment-ordering.md, #136): a
    // revocation never removes or disconnects a bond. A managed bond is demoted to history and its
    // journal entry dropped; from then on it is refused for admission, the Android Auto profile, HFP
    // authorization and reconnect, and only the owner (or infotainment) unpairs it.
    if (!address_valid(identity.address) || !address_valid(identity.adapter)) return Error{ErrorCode::helper_rejected};
    const bool authority = impl_->managed.revocable(identity) || impl_->revoked.contains(identity) ||
                           impl_->pending.contains(identity) || impl_->provisional_adoptions.contains(identity);
    if (!impl_->current_owner()) {
        log_revocation_failure("system-helper: bond revoke could not resolve the BlueZ owner");
        return Error{ErrorCode::helper_unavailable};
    }
    if (!authority) return Error{ErrorCode::helper_rejected};
    // The receiver revokes it: no longer awaiting its answer.
    if ((impl_->allowed && impl_->allowed->device.identity == identity) ||
        (impl_->connected && impl_->connected->device.identity == identity)) impl_->close_window();
    std::erase(impl_->awaiting, identity);
    if (impl_->adoption && impl_->adoption->observed.device.identity == identity) impl_->clear_adoption();
    // A forgotten phone's lost-link note goes with it (its window was already closed).
    if (impl_->lost_link && impl_->lost_link->identity == identity) impl_->lost_link.reset();
    // Demoted first: once forgotten, the bond is never admitted (services, reconnect) again and is
    // never taken as acceptance of a later enrolment of the same identity. Success only once every
    // write is confirmed durable; otherwise the receiver retries.
    const bool demoted = impl_->demote(identity);
    std::erase_if(impl_->observations, [&](const auto& item) { return item.second.device.identity == identity; });
    if (!demoted || (impl_->pending.contains(identity) && !impl_->pending.forget(identity)) ||
        (impl_->provisional_adoptions.contains(identity) && !impl_->provisional_adoptions.forget(identity))) {
        log_revocation_failure("system-helper: bond revoke could not confirm durable state");
        return Error{ErrorCode::helper_unavailable};
    }
    return {};
}
}
