// SPDX-License-Identifier: GPL-3.0-or-later
#include "BusClientImpl.hpp"
#include <algorithm>
#include <variant>
#include <sys/socket.h>
#include <unistd.h>

namespace aa::helper {
BusClient::BusClient(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
BusClient::~BusClient() = default;
core::Result<ObservedPeer> BusClient::poll_bootstrap(Source source, HandoffFailure& failure) {
    const auto until = Clock::now() + std::chrono::milliseconds(1000);
    std::unique_lock lock{impl_->mutex, std::defer_lock};
    if (!lock.try_lock_until(until)) return Error{ErrorCode::timeout};
    MessageWriter writer; writer.put_u64(source.generation).put_u64(source.confirmation);
    ObservedPeer peer;
    const auto result = impl_->rpc("PollBootstrapV1", "tt", writer, until, &peer, &failure);
    if (!result) return result.error();
    if (!peer.handle) return Error{ErrorCode::helper_rejected};
    return peer;
}
core::Result<BootstrapWait> BusClient::bootstrap_wait(Source source) {
    const auto until = Clock::now() + std::chrono::milliseconds(1000);
    std::unique_lock lock{impl_->mutex, std::defer_lock};
    if (!lock.try_lock_until(until)) return Error{ErrorCode::timeout};
    MessageWriter writer; writer.put_u64(source.generation).put_u64(source.confirmation);
    const auto result = impl_->rpc("GetBootstrapWaitV1", "tt", writer, until);
    if (!result) return result.error();
    if (result.value() > static_cast<std::uint64_t>(BootstrapWait::no_bluetooth_link))
        return Error{ErrorCode::helper_protocol_mismatch};
    return static_cast<BootstrapWait>(result.value());
}
core::Result<void> BusClient::authorize_bootstrap(Source source, std::uint64_t handle, bool allow, bool ready) {
    const auto until = Clock::now() + std::chrono::milliseconds(1000);
    std::unique_lock lock{impl_->mutex, std::defer_lock};
    if (!lock.try_lock_until(until)) return Error{ErrorCode::timeout};
    MessageWriter writer; writer.put_u64(source.generation).put_u64(source.confirmation).put_u64(handle)
        .put_u32(allow ? 1U : 0U).put_u32(ready ? 1U : 0U);
    const auto result = impl_->rpc("AuthorizeBootstrapV1", "tttuu", writer, until);
    return result ? core::Result<void>{} : core::Result<void>{result.error()};
}
core::Result<ApSnapshot> BusClient::get_ap_credentials(Source source, std::uint64_t handle) {
    const auto until = Clock::now() + std::chrono::milliseconds(1000);
    std::unique_lock lock{impl_->mutex, std::defer_lock};
    if (!lock.try_lock_until(until)) return Error{ErrorCode::timeout};
    MessageWriter writer; writer.put_u64(source.generation).put_u64(source.confirmation).put_u64(handle);
    ApSnapshot snapshot;
    const auto result = impl_->rpc("GetAPCredentialsV1", "ttt", writer, until, nullptr, nullptr, &snapshot);
    if (!result) return result.error();
    return snapshot;
}
core::Result<std::unique_ptr<BusClient>> BusClient::system(trust::ApprovedPhoneStore& store) {
    // #89 L12: the system bus socket itself must be root-owned (SO_PEERCRED)
    // before AUTH, Hello or the helper-UID checks in rpc() are attempted.
    auto connection = BusConnection::connect_system();
    if (!connection) return Error{ErrorCode::helper_unavailable};
    return std::unique_ptr<BusClient>{new BusClient{std::make_unique<Impl>(std::move(connection.value()), store)}};
}
core::Result<std::unique_ptr<BusClient>> BusClient::private_bus(const std::string& address,
                                                            trust::ApprovedPhoneStore& store) {
    // Explicit private buses are the caller's own (or root's) daemon.
    auto connection = BusConnection::connect_private(address, BusOwner::root_or_self());
    if (!connection) return Error{ErrorCode::helper_unavailable};
    return std::unique_ptr<BusClient>{new BusClient{std::make_unique<Impl>(std::move(connection.value()), store)}};
}
core::Result<std::unique_ptr<BusClient>> BusClient::private_bus_for_test(const std::string& address,
                                                                     trust::ApprovedPhoneStore& store) {
    if (::getuid() != ::geteuid()) return Error{ErrorCode::helper_rejected};
    auto client = private_bus(address, store);
    if (client) client.value()->impl_->helper_uid = ::getuid();
    return client;
}
core::Result<void> BusClient::confirmed(core::ConsumerId generation, core::PairingRequestId source) {
    const auto until = Clock::now() + std::chrono::milliseconds(1000);
    // Called by ControlService on the store owner thread, so the approvals can be read here.
    const auto approved = approved_bonds(impl_->store);
    if (!approved) return approved.error();
    std::unique_lock lock{impl_->mutex, std::defer_lock};
    if (!lock.try_lock_until(until) || Clock::now() >= until) return Error{ErrorCode::timeout};
    // The helper opens no enrolment before its first reconciliation: reconcile an incarnation this
    // client has not reconciled yet (a no-op check otherwise), within the same budget.
    if (const auto reconciled = impl_->reconcile(approved.value(), false, until); !reconciled) return reconciled.error();
    if (Clock::now() >= until) return Error{ErrorCode::timeout};
    if (impl_->pending.size() + 2 > SystemHelper::kMaxPending) return Error{ErrorCode::helper_rejected};
    for (const auto action : {Action::acquire_ap, Action::open_pairing}) {
        MessageWriter writer;
        writer.put_u64(generation.value).put_u64(source.value)
              .put_u32(static_cast<std::uint32_t>(action)).put_u32(action == Action::acquire_ap ? 36U : 0U);
        const auto grant = impl_->rpc("Issue", "ttuu", writer, until);
        if (!grant || !grant.value()) {
            (void)impl_->invalidate_locked({generation.value, source.value}, until);
            return grant ? Error{ErrorCode::helper_protocol_mismatch} : grant.error();
        }
        impl_->pending.push_back({{generation.value, source.value}, action, grant.value()});
    }
    const auto pairing = impl_->pending.back();
    impl_->pending.pop_back();
    const auto opened = impl_->execute({Action::open_pairing, 0, pairing.grant}, until);
    if (!opened || opened.value() != State::active) {
        (void)impl_->invalidate_locked({generation.value, source.value}, until);
        return opened ? Error{ErrorCode::helper_unavailable} : opened.error();
    }
    impl_->active_source = Source{generation.value, source.value};
    return {};
}
core::Result<State> BusClient::acquire_ap(Source source, std::uint32_t channel) {
    const auto until = Clock::now() + std::chrono::milliseconds(1000);
    if (!source.generation || !source.confirmation || !ap_channel_allowed(channel)) return Error{ErrorCode::helper_rejected};
    std::unique_lock lock{impl_->mutex, std::defer_lock};
    if (!lock.try_lock_until(until) || Clock::now() >= until) return Error{ErrorCode::timeout};
    MessageWriter writer;
    writer.put_u64(source.generation).put_u64(source.confirmation)
        .put_u32(static_cast<std::uint32_t>(Action::acquire_ap)).put_u32(channel);
    const auto grant = impl_->rpc("Issue", "ttuu", writer, until);
    if (!grant) return grant.error();
    if (!grant.value()) return Error{ErrorCode::helper_protocol_mismatch};
    const auto result = impl_->execute({Action::acquire_ap, channel, grant.value()}, until);
    if (!result || result.value() == State::unavailable) {
        (void)impl_->invalidate_locked(source, until);
        return result ? Error{ErrorCode::helper_unavailable} : result.error();
    }
    impl_->active_source = source;
    impl_->ap_source = source;
    return result;
}
core::Result<void> BusClient::cancel(core::ConsumerId generation, core::PairingRequestId source) {
    return impl_->invalidate({generation.value, source.value});
}
void BusClient::teardown(core::ConsumerId generation) { impl_->invalidate_for_teardown({generation.value, 0}); }
RevocationAttempt BusClient::forgotten_v1(const RevocationV1& snapshot, const RevocationProgress& progress) {
    const auto until = Clock::now() + std::chrono::milliseconds(1000);
    const auto peer = revocation_peer(snapshot);
    RevocationAttempt report;
    if (progress.ap == RevocationLeg::complete) report.ap = {};
    const bool needs_bond = peer && (snapshot.phone || progress.bond.has_value());
    if (needs_bond) report.bond = progress.bond == RevocationLeg::complete ? core::Result<void>{} :
                                                                        core::Result<void>{Error{ErrorCode::timeout}};
    report.retirement = progress.retirements.empty() ? core::Result<void>{} :
                                                     core::Result<void>{Error{ErrorCode::timeout}};
    std::unique_lock lock{impl_->mutex, std::defer_lock};
    if (!lock.try_lock_until(until) || Clock::now() >= until) {
        if (progress.ap != RevocationLeg::complete) report.ap = Error{ErrorCode::timeout};
        return report;
    }
    // ControlService derives retirements from the snapshot's identity. Their
    // invalidate_locked calls below clear only that phone's local authority.
    const bool bond_pending = needs_bond && progress.bond != RevocationLeg::complete;
    if (!progress.retirements.empty()) {
        const auto now = Clock::now();
        const int slices = 1 + (progress.ap != RevocationLeg::complete ? 1 : 0) + (bond_pending ? 1 : 0);
        // All closed IDs share one cleanup slice; each unfinished external leg
        // retains its own share even if the first Invalidate reply stalls.
        const auto deadline = std::min(until, now + std::min((until - now) / slices,
            std::chrono::duration_cast<Clock::duration>(std::chrono::milliseconds(500))));
        report.retirement = {};
        for (const auto& source : progress.retirements) {
            const auto result = impl_->invalidate_locked({source.generation.value, source.request.value}, deadline);
            if (!result) { report.retirement = result.error(); break; }
            ++report.retired;
        }
    }
    if (progress.ap != RevocationLeg::complete) {
        const auto now = Clock::now();
        const auto allowance = bond_pending ? (until - now) / 2 : until - now;
        const auto deadline = std::min(until, now + std::min(allowance,
            std::chrono::duration_cast<Clock::duration>(std::chrono::milliseconds(500))));
        MessageWriter writer;
        writer.put_u64(snapshot.phone.value);
        const auto result = impl_->rpc("RevokeAP1", "t", writer, deadline);
        report.ap = result ? core::Result<void>{} : core::Result<void>{result.error()};
    }
    if (bond_pending) {
        const auto deadline = std::min(until, Clock::now() + std::chrono::milliseconds(500));
        report.bond = impl_->revoke(*peer, deadline);
    }
    return report;
}
bool BusClient::connected() const {
    const std::lock_guard lock{impl_->mutex};
    return impl_->bus.native_handle() >= 0;
}
core::Result<ApBaseline> BusClient::ap_baseline() {
    const auto until = Clock::now() + std::chrono::milliseconds(750);
    std::unique_lock lock{impl_->mutex, std::defer_lock};
    if (!lock.try_lock_until(until)) return Error{ErrorCode::timeout};
    const auto result = impl_->rpc("GetBaselineV1", "", {}, until);
    if (!result) return result.error();
    if (result.value() > static_cast<std::uint64_t>(ApBaseline::busy))
        return Error{ErrorCode::helper_protocol_mismatch};
    // A unique sender can still reply after losing the well-known name.
    const auto owner = impl_->bus.get_name_owner(ipc::BusName{kBusName});
    if (!owner || owner.value().value != impl_->helper_owner || Clock::now() >= until)
        return Error{ErrorCode::helper_unavailable};
    return static_cast<ApBaseline>(result.value());
}
core::Result<BluetoothBaseline> BusClient::bluetooth_baseline() {
    const auto until = Clock::now() + std::chrono::milliseconds(750);
    std::unique_lock lock{impl_->mutex, std::defer_lock};
    if (!lock.try_lock_until(until)) return Error{ErrorCode::timeout};
    const auto result = impl_->rpc("GetBluetoothBaselineV1", "", {}, until);
    if (!result) return result.error();
    if (result.value() > static_cast<std::uint64_t>(BluetoothBaseline::refusing))
        return Error{ErrorCode::helper_protocol_mismatch};
    // A unique sender can still reply after losing the well-known name.
    const auto owner = impl_->bus.get_name_owner(ipc::BusName{kBusName});
    if (!owner || owner.value().value != impl_->helper_owner || Clock::now() >= until)
        return Error{ErrorCode::helper_unavailable};
    return static_cast<BluetoothBaseline>(result.value());
}
core::Result<State> BusClient::register_profile() {
    const auto until = Clock::now() + std::chrono::milliseconds(1000);
    std::unique_lock lock{impl_->mutex, std::defer_lock};
    if (!lock.try_lock_until(until) || Clock::now() >= until) return Error{ErrorCode::timeout};
    return impl_->execute({Action::register_profile, 0, 0}, until);
}
core::Result<State> BusClient::unregister_profile() {
    const auto until = Clock::now() + std::chrono::milliseconds(1000);
    std::unique_lock lock{impl_->mutex, std::defer_lock};
    if (!lock.try_lock_until(until) || Clock::now() >= until) return Error{ErrorCode::timeout};
    return impl_->execute({Action::unregister_profile, 0, 0}, until);
}
core::Result<State> BusClient::retire_bluetooth() {
    const auto until = Clock::now() + std::chrono::milliseconds(1000);
    std::unique_lock lock{impl_->mutex, std::defer_lock};
    if (!lock.try_lock_until(until) || Clock::now() >= until) return Error{ErrorCode::timeout};
    return impl_->execute({Action::retire_bluetooth, 0, 0}, until);
}
std::uint64_t BusClient::owner_generation() const noexcept {
    return impl_->owner_generation.load();
}
std::string BusClient::helper_owner() const {
    const std::lock_guard lock{impl_->mutex};
    return impl_->helper_owner;
}
core::Result<void> BusClient::release_ap(Source source) {
    const auto until = Clock::now() + std::chrono::milliseconds(750);
    std::unique_lock lock{impl_->mutex, std::defer_lock};
    if (!lock.try_lock_until(until)) return Error{ErrorCode::timeout};
    if (!source.generation || !source.confirmation ||
        (impl_->ap_source && *impl_->ap_source != source)) return Error{ErrorCode::helper_rejected};
    const auto result = impl_->execute({Action::release_ap, 0, 0}, until);
    if (!result) return result.error();
    // Retire the credential binding and one-use authority even on a lost acquire reply.
    return impl_->invalidate_locked(source, until);
}
core::Result<State> BusClient::status(Action action) {
    const auto until = Clock::now() + std::chrono::milliseconds(1000);
    if (action != Action::ap_status && action != Action::usb_status && action != Action::modem_status &&
        action != Action::profile_status)
        return Error{ErrorCode::invalid_argument};
    std::unique_lock lock{impl_->mutex, std::defer_lock};
    if (!lock.try_lock_until(until) || Clock::now() >= until) return Error{ErrorCode::timeout};
    return impl_->execute({action, 0, 0}, until);
}
core::Result<State> BusClient::reconnect(const trust::TransportIdentity& identity) {
    const auto until = Clock::now() + std::chrono::milliseconds(1000);
    const auto key = trust::validated_key(identity);
    if (!key || impl_->store.lookup(trust::PhoneIdentity{key.value()}) != trust::Decision::approved)
        return Error{ErrorCode::trust_unknown_phone};
    // Runs on the store owner thread, so the approvals can be read here.
    if (!impl_->store.pending_adoptions().empty()) return Error{ErrorCode::helper_unavailable};
    const auto approved = approved_bonds(impl_->store);
    if (!approved) return approved.error();
    std::unique_lock lock{impl_->mutex, std::defer_lock};
    if (!lock.try_lock_until(until) || Clock::now() >= until) return Error{ErrorCode::timeout};
    // A helper incarnation this client has not reconciled admits nothing: reconcile first.
    if (const auto reconciled = impl_->reconcile(approved.value(), false, until); !reconciled) return reconciled.error();
    const auto* wireless = std::get_if<trust::WirelessIdentity>(&identity);
    if (!wireless) return Error{ErrorCode::trust_unknown_phone};
    // The named phone wins over every other bonded or connected device (#244).
    // BlueZ and the helper spell addresses in upper case; the store matches either case.
    const auto named = trust::canonical_wireless(*wireless);
    const auto peer = impl_->observe_named({named.bond_address, named.adapter}, until);
    if (!peer) return peer.error();
    const trust::TransportIdentity observed{trust::WirelessIdentity{peer.value().identity.address, peer.value().identity.adapter}};
    if (trust::identity_key(observed) != key.value()) return Error{ErrorCode::trust_unknown_phone};
    MessageWriter writer; writer.put_u64(peer.value().handle);
    const auto result = impl_->rpc("ReconnectPeerV1", "t", writer, until);
    if (!result) return result.error();
    if (result.value() != static_cast<std::uint64_t>(State::active)) return Error{ErrorCode::helper_rejected};
    return State::active;
}
core::Result<trust::TransportIdentity> BusClient::reconnect_observed() {
    const auto until = Clock::now() + std::chrono::milliseconds(1000);
    // Runs on the store owner thread, so the approvals can be read here.
    if (!impl_->store.pending_adoptions().empty()) return Error{ErrorCode::helper_unavailable};
    const auto approved = approved_bonds(impl_->store);
    if (!approved) return approved.error();
    if (approved.value().empty()) return Error{ErrorCode::trust_unknown_phone};
    std::unique_lock lock{impl_->mutex, std::defer_lock};
    if (!lock.try_lock_until(until) || Clock::now() >= until) return Error{ErrorCode::timeout};
    if (const auto reconciled = impl_->reconcile(approved.value(), false, until); !reconciled) return reconciled.error();
    const auto peer = impl_->observe(until);
    if (!peer) return peer.error();
    const trust::TransportIdentity observed{trust::WirelessIdentity{peer.value().identity.address, peer.value().identity.adapter}};
    const auto key = trust::validated_key(observed);
    if (!key || impl_->store.lookup(trust::PhoneIdentity{key.value()}) != trust::Decision::approved)
        return Error{ErrorCode::trust_unknown_phone};
    MessageWriter writer; writer.put_u64(peer.value().handle);
    const auto result = impl_->rpc("ReconnectPeerV1", "t", writer, until);
    if (!result) return result.error();
    if (result.value() != static_cast<std::uint64_t>(State::active)) return Error{ErrorCode::helper_rejected};
    return observed;
}
core::Result<std::optional<PeerIdentity>> BusClient::prepare(core::ConsumerId generation, core::PairingRequestId source) {
    const auto until = Clock::now() + std::chrono::milliseconds(1000);
    std::unique_lock lock{impl_->mutex, std::defer_lock};
    if (!lock.try_lock_until(until)) return Error{ErrorCode::timeout};
    const auto peer = impl_->observe(until);
    if (!peer) return peer.error();
    // Bound first: a failed prepare is cancelled by the caller, and that Invalidate discards the
    // observation bound to this source.
    MessageWriter writer;
    writer.put_u64(generation.value).put_u64(source.value).put_u64(peer.value().handle);
    const auto bound = impl_->rpc("BindPeerV1", "ttt", writer, until);
    if (!bound) return bound.error();
    // A phone that is already approved cannot be enrolled again: refuse it here, before a
    // PairingRequest or a grant exists (#244). The store alone does not decide: an approval the
    // helper does not admit is enrolled again (bond_reconcile_unadmitted_enrol_again). Every
    // approval admitted answers for this one too; otherwise the helper is asked about this phone.
    // (A 1.5 helper cannot say: its enrolment is refused at ConfirmPhonePairing, as before.)
    const auto key = trust::validated_key(trust::WirelessIdentity{peer.value().identity.address, peer.value().identity.adapter});
    if (key && impl_->store.lookup(trust::PhoneIdentity{key.value()}) == trust::Decision::approved) {
        const auto approved = approved_bonds(impl_->store);
        if (!approved) return approved.error();
        const auto reconciled = impl_->reconcile(approved.value(), false, until);
        if (!reconciled) return reconciled.error();
        if (!static_cast<std::uint32_t>(reconciled.value())) return Error{ErrorCode::helper_rejected};
        const auto admitted = impl_->admits(peer.value().identity, until);
        if (!admitted) return admitted.error();
        if (admitted.value()) return Error{ErrorCode::helper_rejected};
    }
    return std::optional<PeerIdentity>{peer.value().identity};
}
core::Result<std::uint64_t> BusClient::prepare_adopt(core::ConsumerId generation, core::PairingRequestId request,
                                                     const PeerIdentity& peer) {
    const auto until = Clock::now() + std::chrono::milliseconds(1000);
    if (!impl_->store.pending_adoptions().empty()) return Error{ErrorCode::helper_unavailable};
    const auto approved = approved_bonds(impl_->store);
    if (!approved) return approved.error();
    std::unique_lock lock{impl_->mutex, std::defer_lock};
    if (!lock.try_lock_until(until) || Clock::now() >= until) return Error{ErrorCode::timeout};
    if (const auto reconciled = impl_->reconcile(approved.value(), false, until); !reconciled) return reconciled.error();
    MessageWriter writer;
    writer.put_u64(generation.value).put_u64(request.value).put_string(peer.address).put_string(peer.adapter);
    const auto token = impl_->rpc("PrepareAdoptPeerV1", "ttss", writer, until);
    if (!token) return token.error();
    if (!token.value()) return Error{ErrorCode::helper_rejected};
    return token.value();
}
core::Result<void> BusClient::provisional_adopt(core::ConsumerId generation, core::PairingRequestId request,
                                                std::uint64_t token) {
    const auto until = Clock::now() + std::chrono::milliseconds(1000);
    std::unique_lock lock{impl_->mutex, std::defer_lock};
    if (!lock.try_lock_until(until) || Clock::now() >= until) return Error{ErrorCode::timeout};
    MessageWriter writer;
    writer.put_u64(generation.value).put_u64(request.value).put_u64(token);
    const auto ok = impl_->rpc("ProvisionalAdoptPeerV1", "ttt", writer, until);
    return ok ? core::Result<void>{} : core::Result<void>{ok.error()};
}
core::Result<void> BusClient::commit_adopt(core::ConsumerId generation, core::PairingRequestId request,
                                           std::uint64_t token, std::uint64_t stored_marker) {
    const auto until = Clock::now() + std::chrono::milliseconds(1000);
    std::unique_lock lock{impl_->mutex, std::defer_lock};
    if (!lock.try_lock_until(until) || Clock::now() >= until) return Error{ErrorCode::timeout};
    MessageWriter writer;
    writer.put_u64(generation.value).put_u64(request.value).put_u64(token).put_u64(stored_marker);
    const auto ok = impl_->rpc("CommitAdoptPeerV1", "tttt", writer, until);
    return ok ? core::Result<void>{} : core::Result<void>{ok.error()};
}
core::Result<void> BusClient::abort_adopt(core::ConsumerId generation, core::PairingRequestId request,
                                          std::uint64_t token) {
    const auto until = Clock::now() + std::chrono::milliseconds(1000);
    std::unique_lock lock{impl_->mutex, std::defer_lock};
    if (!lock.try_lock_until(until) || Clock::now() >= until) return Error{ErrorCode::timeout};
    MessageWriter writer;
    writer.put_u64(generation.value).put_u64(request.value).put_u64(token);
    const auto ok = impl_->rpc("AbortAdoptPeerV1", "ttt", writer, until);
    return ok ? core::Result<void>{} : core::Result<void>{ok.error()};
}
core::Result<bool> BusClient::adopt_committed(const PeerIdentity& peer) {
    const auto until = Clock::now() + std::chrono::milliseconds(1000);
    std::unique_lock lock{impl_->mutex, std::defer_lock};
    if (!lock.try_lock_until(until) || Clock::now() >= until) return Error{ErrorCode::timeout};
    MessageWriter writer;
    writer.put_string(peer.address).put_string(peer.adapter);
    const auto committed = impl_->rpc("AdoptCommittedV1", "ss", writer, until);
    if (!committed) return committed.error();
    if (committed.value() > 1) return Error{ErrorCode::helper_protocol_mismatch};
    return committed.value() == 1;
}
core::Result<Response> BusClient::call(const Request& request, core::Milliseconds timeout,
                                      core::CancellationToken cancellation) {
    const auto began = Clock::now();
    if (cancellation.stop_requested()) return Error{ErrorCode::cancelled};
    if (timeout.count <= 0) return Error{ErrorCode::timeout};
    const auto until = began + std::chrono::milliseconds(std::min<std::int64_t>(timeout.count, 1000));
    std::unique_lock lock{impl_->mutex, std::defer_lock};
    while (!lock.owns_lock()) {
        if (cancellation.stop_requested()) return Error{ErrorCode::cancelled};
        if (Clock::now() >= until) return Error{ErrorCode::timeout};
        (void)lock.try_lock_until(std::min(until, Clock::now() + std::chrono::milliseconds(5)));
    }
    if (cancellation.stop_requested()) return Error{ErrorCode::cancelled};
    if (Clock::now() >= until) return Error{ErrorCode::timeout};
    // Declared after lock: callback destruction waits for any running interrupt
    // before ownership can pass to another transaction.
    std::stop_callback interrupt{cancellation, [fd = impl_->bus.native_handle()] {
        (void)::shutdown(fd, SHUT_RDWR);
    }};
    Action action{};
    switch (request.op) {
    case Operation::ensure_access_point: action = Action::acquire_ap; break;
    case Operation::teardown_access_point: action = Action::release_ap; break;
    case Operation::register_bluez_profile: action = Action::register_profile; break;
    case Operation::unregister_bluez_profile: action = Action::unregister_profile; break;
    case Operation::open_pairing_window: action = Action::open_pairing; break;
    case Operation::apply_usb_policy:
    case Operation::exclude_modem_manager: return Error{ErrorCode::helper_unavailable};
    }
    std::uint64_t grant{};
    bool poll_ap = false;
    if (action == Action::acquire_ap || action == Action::open_pairing) {
        const Source explicit_source{request.consumer_generation.value, request.confirmation_source.value};
        const auto source = explicit_source.generation || explicit_source.confirmation ?
                            std::optional<Source>{explicit_source} : impl_->active_source;
        if (!source || !source->generation || !source->confirmation)
            return Error{ErrorCode::helper_rejected};
        const auto found = std::find_if(impl_->pending.begin(), impl_->pending.end(),
                                       [action, source](const Impl::Pending& p) {
                                           return p.action == action && p.source == *source;
                                       });
        if (found == impl_->pending.end()) {
            if (action != Action::acquire_ap || impl_->ap_source != source) return Error{ErrorCode::helper_rejected};
            poll_ap = true;
        }
        if (cancellation.stop_requested()) return Error{ErrorCode::cancelled};
        if (Clock::now() >= until) return Error{ErrorCode::timeout};
        if (!poll_ap) {
            grant = found->grant;
            impl_->pending.erase(found);
        }
    }
    if (action == Action::acquire_ap && !ap_channel_allowed(request.channel)) return Error{ErrorCode::helper_rejected};
    const auto result = impl_->execute({poll_ap ? Action::ap_status : action,
        action == Action::acquire_ap && !poll_ap ? request.channel : 0U, grant}, until);
    if (cancellation.stop_requested()) return Error{ErrorCode::cancelled};
    if (!result) return result.error();
    if (action == Action::acquire_ap) {
        if (!poll_ap && result.value() != State::unavailable) impl_->ap_source = impl_->active_source;
        return Response{result.value() == State::active};
    }
    return Response{result.value() != State::unavailable};
}
}
