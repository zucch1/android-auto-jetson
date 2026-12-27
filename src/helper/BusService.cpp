// SPDX-License-Identifier: GPL-3.0-or-later
#include <aa/helper/BusService.hpp>
#include "../ipc/dbus_adapter/BusConnection.hpp"
#include <algorithm>
#include <poll.h>

namespace aa::helper {
namespace {
using namespace ipc::dbus_adapter;
using Clock = std::chrono::steady_clock;
class BusIdentity final : public IdentityLookup {
public:
    BusIdentity(BusConnection connection, IdentityPolicy policy)
        : connection_(std::move(connection)), policy_(std::move(policy)) {}
    core::Result<ReceiverIdentity> resolve(const std::string& sender) override {
        const auto until = Clock::now() + std::chrono::milliseconds(500);
        connection_.deadline(until);
        const ipc::BusName name{sender};
        const auto uid = connection_.get_connection_unix_uid(name);
        const auto pid = connection_.get_connection_unix_pid(name);
        if (!uid || !pid) return Error{ErrorCode::helper_rejected};
        return inspect_process(sender, uid.value(), pid.value(), policy_, until);
    }
    core::Result<bool> name_has_owner(const std::string& sender) override {
        connection_.deadline(Clock::now() + std::chrono::milliseconds(200));
        return connection_.name_has_owner(ipc::BusName{sender});
    }
private:
    BusConnection connection_;
    IdentityPolicy policy_;
};
bool valid_action(std::uint32_t value) {
    return value >= static_cast<std::uint32_t>(Action::acquire_ap) &&
           value <= static_cast<std::uint32_t>(Action::retire_bluetooth);
}
}
struct BusService::Impl {
    BusConnection export_bus;
    BusIdentity identities;
    SystemHelper helper;
    Clock::time_point next_tick{Clock::now()};
    Impl(BusConnection bus, BusConnection credentials, IdentityPolicy policy, Backend& backend)
        : export_bus(std::move(bus)), identities(std::move(credentials), std::move(policy)),
          helper(identities, backend) {}
    core::Result<void> dispatch(const ParsedMessage& message) {
        if (message.type != MessageType::method_call) return {};
        core::Result<std::uint64_t> result{Error{ErrorCode::helper_protocol_mismatch}};
        Cursor body{message.body};
        std::optional<ObservedPeer> peer;
        std::optional<PairingComparison> comparison;
        const bool comparison_poll = message.member == "GetPairingComparisonV1";
        const bool polling = message.member == "PollPeerV1" || message.member == "PollNamedPeerV1";
        const bool bootstrap_poll = message.member == "PollBootstrapV1";
        const bool credentials = message.member == "GetAPCredentialsV1";
        std::optional<ApSnapshot> snapshot;
        Source snapshot_source;
        std::uint64_t snapshot_handle{};
        if (message.path == kObjectPath && message.interface_name == kInterface &&
            !message.sender.empty() && message.sender.front() == ':') {
            if (message.member == "PairingBondConfirmedV1" && message.signature == "tt") {
                const auto generation = body.read_u64(); const auto request = body.read_u64();
                if (generation && request && body.done()) {
                    const auto bonded = helper.bond_confirmed(message.sender, {generation.value(), request.value()});
                    result = bonded ? core::Result<std::uint64_t>{bonded.value() ? 1U : 0U} :
                                      core::Result<std::uint64_t>{bonded.error()};
                }
            } else if ((message.member == "PairingBondAcknowledgedV1" || message.member == "PairingBondCommittedV1") &&
                       message.signature == "tt") {
                const auto generation = body.read_u64(); const auto request = body.read_u64();
                if (generation && request && body.done()) {
                    const Source source{generation.value(), request.value()};
                    const auto recorded = message.member == "PairingBondCommittedV1" ?
                        helper.commit_bond(message.sender, source) : helper.acknowledge_bond(message.sender, source);
                    result = recorded ? core::Result<std::uint64_t>{0} : core::Result<std::uint64_t>{recorded.error()};
                }
            } else if ((comparison_poll || message.member == "RespondPairingComparisonV1") &&
                message.signature == (comparison_poll ? "tt" : "tttu")) {
                const auto generation = body.read_u64(); const auto request = body.read_u64();
                if (generation && request) {
                    const Source source{generation.value(), request.value()};
                    if (comparison_poll && body.done()) {
                        const auto fetched = helper.comparison(message.sender, source);
                        if (fetched) { comparison = fetched.value(); result = comparison->id; }
                        else result = fetched.error();
                    } else if (!comparison_poll) {
                        const auto id = body.read_u64(); const auto accept = body.read_u32();
                        if (id && accept && accept.value() <= 1 && body.done()) {
                            const auto answered = helper.respond_comparison(message.sender, source, {id.value(), accept.value() != 0});
                            result = answered ? core::Result<std::uint64_t>{0} : core::Result<std::uint64_t>{answered.error()};
                        }
                    }
                }
            } else if ((bootstrap_poll || credentials || message.member == "AuthorizeBootstrapV1") &&
                message.signature == (bootstrap_poll ? "tt" : credentials ? "ttt" : "tttuu")) {
                const auto generation = body.read_u64(); const auto confirmation = body.read_u64();
                if (generation && confirmation) {
                    const Source source{generation.value(), confirmation.value()};
                    if (bootstrap_poll && body.done()) {
                        const auto observed = helper.poll_handoff(message.sender, source);
                        if (observed) { peer = observed.value(); result = peer->handle; } else result = observed.error();
                    } else if (!bootstrap_poll) {
                        const auto handle = body.read_u64();
                        if (credentials && handle && body.done()) {
                            auto fetched = helper.reply_credentials(message.sender, source, handle.value());
                            if (fetched) {
                                snapshot = fetched.value(); snapshot_source = source; snapshot_handle = handle.value(); result = 0;
                            } else result = fetched.error();
                        } else if (!credentials && handle) {
                            const auto allow = body.read_u32(); const auto ready = body.read_u32();
                            if (allow && ready && allow.value() <= 1 && ready.value() <= 1 && body.done()) {
                                const auto authorized = helper.authorize_handoff(message.sender, source, handle.value(), allow.value() != 0, ready.value() != 0);
                                result = authorized ? core::Result<std::uint64_t>{0} : core::Result<std::uint64_t>{authorized.error()};
                            }
                        }
                    }
                }
            } else if (message.member == "PollNamedPeerV1" && message.signature == "ss") {
                const auto address = body.read_string(); const auto adapter = body.read_string();
                if (address && adapter && body.done() && address.value().size() <= 64 && adapter.value().size() <= 64) {
                    const auto observed = helper.observe_named(message.sender, {address.value(), adapter.value()});
                    if (observed) { peer = observed.value(); result = peer->handle; }
                    else result = observed.error();
                }
            } else if (message.member == "PollPeerV1" && message.signature.empty() && body.done()) {
                const auto observed = helper.observe(message.sender);
                if (observed) { peer = observed.value(); result = peer->handle; }
                else result = observed.error();
            } else if (message.member == "BindPeerV1" && message.signature == "ttt") {
                const auto generation = body.read_u64();
                const auto confirmation = body.read_u64();
                const auto handle = body.read_u64();
                if (generation && confirmation && handle && body.done()) {
                    const auto bound = helper.bind(message.sender, {generation.value(), confirmation.value()}, handle.value());
                    result = bound ? core::Result<std::uint64_t>{0} : core::Result<std::uint64_t>{bound.error()};
                }
            } else if (message.member == "GetBootstrapWaitV1" && message.signature == "tt") {
                const auto generation = body.read_u64();
                const auto confirmation = body.read_u64();
                if (generation && confirmation && body.done()) {
                    const auto wait = helper.bootstrap_wait(message.sender, {generation.value(), confirmation.value()});
                    result = wait ? core::Result<std::uint64_t>{static_cast<std::uint64_t>(wait.value())}
                                  : core::Result<std::uint64_t>{wait.error()};
                }
            } else if (message.member == "ReconnectPeerV1" && message.signature == "t") {
                const auto handle = body.read_u64();
                if (handle && body.done()) {
                    const auto connected = helper.reconnect_peer(message.sender, handle.value());
                    result = connected ? core::Result<std::uint64_t>{static_cast<std::uint64_t>(connected.value())}
                                       : core::Result<std::uint64_t>{connected.error()};
                }
            } else if (message.member == "ReconcileBondsV1" && message.signature == "a(ss)") {
                // Bounded before parsing (#95): at most kMaxApprovedBonds (address, adapter)
                // structs of 17-character strings, i.e. 48 bytes each.
                std::vector<PeerIdentity> approved;
                const auto length = body.read_u32();
                bool valid = length && length.value() <= SystemHelper::kMaxApprovedBonds * 48 && body.align(8);
                const auto end = valid ? body.position() + length.value() : 0;
                while (valid && body.position() < end) {
                    if (approved.size() >= SystemHelper::kMaxApprovedBonds || !body.align(8)) { valid = false; break; }
                    const auto address = body.read_string();
                    const auto adapter = body.read_string();
                    if (!address || !adapter || address.value().size() > 17 || adapter.value().size() > 17) { valid = false; break; }
                    approved.push_back({address.value(), adapter.value()});
                }
                if (valid && body.position() == end && body.done()) {
                    const auto reconciled = helper.reconcile_bonds(message.sender, approved);
                    result = reconciled ? core::Result<std::uint64_t>{reconciled.value()} : core::Result<std::uint64_t>{reconciled.error()};
                } else result = Error{ErrorCode::helper_rejected};
            } else if (message.member == "RevokePeerV1" && message.signature == "ss") {
                const auto address = body.read_string();
                const auto adapter = body.read_string();
                if (address && adapter && body.done()) {
                    const auto revoked = helper.revoke_peer(message.sender, {address.value(), adapter.value()});
                    result = revoked ? core::Result<std::uint64_t>{0} : core::Result<std::uint64_t>{revoked.error()};
                }
            } else if (message.member == "Issue" && message.signature == "ttuu") {
                const auto generation = body.read_u64();
                const auto confirmation = body.read_u64();
                const auto action = body.read_u32();
                const auto channel = body.read_u32();
                if (generation && confirmation && action && channel && body.done() && valid_action(action.value()))
                    result = helper.issue(message.sender, {generation.value(), confirmation.value()},
                                          static_cast<Action>(action.value()), channel.value(), Clock::now());
            } else if (message.member == "GetBaselineV1" && message.signature.empty() && body.done()) {
                const auto proof = helper.baseline(message.sender, Clock::now());
                result = proof ? core::Result<std::uint64_t>{static_cast<std::uint64_t>(proof.value())}
                               : core::Result<std::uint64_t>{proof.error()};
            } else if (message.member == "GetBluetoothBaselineV1" && message.signature.empty() && body.done()) {
                const auto proof = helper.bluetooth_baseline(message.sender);
                result = proof ? core::Result<std::uint64_t>{static_cast<std::uint64_t>(proof.value())}
                               : core::Result<std::uint64_t>{proof.error()};
            } else if (message.member == "PrepareAdoptPeerV1" && message.signature == "ttss") {
                const auto generation = body.read_u64();
                const auto request = body.read_u64();
                const auto address = body.read_string();
                const auto adapter = body.read_string();
                if (generation && request && address && adapter && body.done() &&
                    address.value().size() <= 64 && adapter.value().size() <= 64) {
                    result = helper.prepare_adopt(message.sender, {generation.value(), request.value()},
                                                  {address.value(), adapter.value()});
                }
            } else if (message.member == "ProvisionalAdoptPeerV1" && message.signature == "ttt") {
                const auto generation = body.read_u64();
                const auto request = body.read_u64();
                const auto token = body.read_u64();
                if (generation && request && token && body.done()) {
                    const auto ok = helper.provisional_adopt(message.sender, {generation.value(), request.value()},
                                                             token.value());
                    result = ok ? core::Result<std::uint64_t>{0} : core::Result<std::uint64_t>{ok.error()};
                }
            } else if (message.member == "CommitAdoptPeerV1" && message.signature == "tttt") {
                const auto generation = body.read_u64();
                const auto request = body.read_u64();
                const auto token = body.read_u64();
                const auto marker = body.read_u64();
                if (generation && request && token && marker && body.done()) {
                    const auto ok = helper.commit_adopt(message.sender, {generation.value(), request.value()},
                                                        token.value(), marker.value());
                    result = ok ? core::Result<std::uint64_t>{0} : core::Result<std::uint64_t>{ok.error()};
                }
            } else if (message.member == "AbortAdoptPeerV1" && message.signature == "ttt") {
                const auto generation = body.read_u64();
                const auto request = body.read_u64();
                const auto token = body.read_u64();
                if (generation && request && token && body.done()) {
                    const auto ok = helper.abort_adopt(message.sender, {generation.value(), request.value()},
                                                       token.value());
                    result = ok ? core::Result<std::uint64_t>{0} : core::Result<std::uint64_t>{ok.error()};
                }
            } else if (message.member == "AdoptCommittedV1" && message.signature == "ss") {
                const auto address = body.read_string();
                const auto adapter = body.read_string();
                if (address && adapter && body.done() &&
                    address.value().size() <= 64 && adapter.value().size() <= 64) {
                    const auto committed = helper.adopt_committed(message.sender, {address.value(), adapter.value()});
                    result = committed ? core::Result<std::uint64_t>{committed.value() ? 1U : 0U}
                                       : core::Result<std::uint64_t>{committed.error()};
                }
            } else if (message.member == "Execute" && message.signature == "uut") {
                const auto action = body.read_u32();
                const auto channel = body.read_u32();
                const auto grant = body.read_u64();
                if (action && channel && grant && body.done() && valid_action(action.value())) {
                    const auto effect = helper.execute(message.sender, {static_cast<Action>(action.value()),
                                                       channel.value(), grant.value()}, Clock::now());
                    result = effect ? core::Result<std::uint64_t>{static_cast<std::uint64_t>(effect.value())}
                                    : core::Result<std::uint64_t>{effect.error()};
                }
            } else if (message.member == "RevokeAP1" && message.signature == "t") {
                const auto phone = body.read_u64();
                if (phone && body.done()) {
                    const auto revoked = helper.revoke(message.sender, phone.value());
                    result = revoked ? core::Result<std::uint64_t>{0} : core::Result<std::uint64_t>{revoked.error()};
                }
            } else if (message.member == "Invalidate" && message.signature == "tt") {
                const auto generation = body.read_u64();
                const auto confirmation = body.read_u64();
                if (generation && confirmation && body.done()) {
                    const auto invalidated = helper.invalidate(message.sender, {generation.value(), confirmation.value()});
                    result = invalidated ? core::Result<std::uint64_t>{0} : core::Result<std::uint64_t>{invalidated.error()};
                }
            }
        }
        core::Result<void> sent{Error{ErrorCode::helper_unavailable}};
        const auto transmit = [&] {
            for (;;) {
                MessageWriter reply;
                const auto wipe_body = reply.protect_body(credentials);
                reply.destination(message.sender).reply_serial(message.serial);
                reply.body_signature(comparison_poll ? "utuss" : credentials ? "utssssut" : bootstrap_poll ? "utssu" : polling ? "utss" : "ut")
                    .put_u32(result ? 0U : static_cast<std::uint32_t>(result.error().code())).put_u64(result ? result.value() : 0);
                if (comparison_poll) reply.put_u32(comparison ? comparison->number : 0)
                    .put_string(comparison ? comparison->peer.address : "").put_string(comparison ? comparison->peer.adapter : "");
                if (polling || bootstrap_poll) reply.put_string(peer ? peer->identity.address : "").put_string(peer ? peer->identity.adapter : "");
                if (bootstrap_poll) reply.put_u32(static_cast<std::uint32_t>(helper.handoff_failure(message.sender)));
                if (credentials) reply.put_string(snapshot ? snapshot->ssid : "").put_string(snapshot ? std::string_view{snapshot->password} : std::string_view{})
                    .put_string(snapshot ? snapshot->bssid : "").put_string(snapshot ? snapshot->ip : "")
                    .put_u32(snapshot ? snapshot->port : 0).put_u64(snapshot ? snapshot->generation : 0);
                auto until = Clock::now() + std::chrono::milliseconds(500);
                if (snapshot) {
                    const auto authority = helper.snapshot_deadline();
                    if (authority.expired()) { snapshot.reset(); result = Error{ErrorCode::helper_rejected}; continue; }
                    if (authority.until != Clock::time_point::max()) until = std::min(until, Clock::now() + (authority.until - authority.now()));
                }
                export_bus.deadline(until);
                const auto reply_sent = export_bus.send_message(MessageType::method_return, reply, credentials);
                sent = reply_sent ? core::Result<void>{} : core::Result<void>{reply_sent.error()};
                return;
            }
        };
        if (snapshot) {
            if (helper.transmit_snapshot(message.sender, {snapshot_source, snapshot_handle, snapshot->generation}, transmit)) return sent;
            snapshot.reset(); result = Error{ErrorCode::helper_rejected};
        }
        transmit(); return sent;
    }
};
BusService::BusService(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
BusService::~BusService() { if (impl_) impl_->helper.bus_lost(); }
BusService::BusService(BusService&&) noexcept = default;
BusService& BusService::operator=(BusService&& other) noexcept {
    if (this != &other) {
        if (impl_) impl_->helper.bus_lost();
        impl_ = std::move(other.impl_);
    }
    return *this;
}
core::Result<BusService> BusService::system(IdentityPolicy policy, Backend& backend) {
    // #89 L12: both connections refuse a system bus socket not owned by root.
    auto bus = BusConnection::connect_system();
    auto credentials = BusConnection::connect_system();
    if (!bus || !credentials) return Error{ErrorCode::helper_unavailable};
    if (!bus.value().request_name(ipc::BusName{kBusName})) return Error{ErrorCode::helper_unavailable};
    return BusService{std::make_unique<Impl>(std::move(bus.value()), std::move(credentials.value()),
                                           std::move(policy), backend)};
}
core::Result<BusService> BusService::private_bus(const std::string& address,
                                               IdentityPolicy policy, Backend& backend) {
    // Private host verification: the bus daemon must be this UID's (or root's).
    auto bus = BusConnection::connect_private(address, BusOwner::root_or_self());
    auto credentials = BusConnection::connect_private(address, BusOwner::root_or_self());
    if (!bus || !credentials) return Error{ErrorCode::helper_unavailable};
    if (!bus.value().request_name(ipc::BusName{kBusName})) return Error{ErrorCode::helper_unavailable};
    return BusService{std::make_unique<Impl>(std::move(bus.value()), std::move(credentials.value()),
                                           std::move(policy), backend)};
}
core::Result<void> BusService::cycle() {
    if (Clock::now() >= impl_->next_tick) {
        impl_->helper.tick(Clock::now());
        impl_->next_tick = Clock::now() + std::chrono::seconds(1);
    }
    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(impl_->next_tick - Clock::now()).count();
    ::pollfd fd{impl_->export_bus.native_handle(), POLLIN, 0};
    const int ready = ::poll(&fd, 1, static_cast<int>(std::clamp<std::int64_t>(remaining, 0, 20)));
    if (ready < 0 && errno == EINTR) return {};
    if (ready < 0 || (ready > 0 && (fd.revents & (POLLERR | POLLHUP | POLLNVAL)))) {
        impl_->helper.bus_lost();
        return Error{ErrorCode::helper_unavailable};
    }
    if (!ready) { impl_->helper.platform_tick(); return {}; }
    impl_->export_bus.deadline(Clock::now() + std::chrono::milliseconds(500));
    const auto message = impl_->export_bus.read_message();
    if (!message) {
        if (message.error().code() == ErrorCode::transport_message_dropped) {
            impl_->helper.platform_tick();
            return {};
        }
        impl_->helper.bus_lost();
        return message.error();
    }
    const auto result = impl_->dispatch(message.value());
    if (!result) impl_->helper.bus_lost();
    else impl_->helper.platform_tick();
    return result;
}
}
