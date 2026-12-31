// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <aa/helper/BusClient.hpp>
#include <aa/helper/BusService.hpp>
#include "../ipc/dbus_adapter/BusConnection.hpp"
#include "RevocationLog.hpp"
#include <atomic>
#include <mutex>

namespace aa::helper {
using namespace ipc::dbus_adapter;
using Clock = std::chrono::steady_clock;
struct BusClient::Impl {
    std::timed_mutex mutex;
    BusConnection bus;
    trust::ApprovedPhoneStore& store;
    struct Pending { Source source; Action action; std::uint64_t grant; };
    std::vector<Pending> pending;
    std::optional<Source> active_source;
    std::optional<Source> ap_source;
    std::string helper_owner;
    std::atomic<std::uint64_t> owner_generation{};
    void replace_owner(std::string owner) {
        pending.clear();
        active_source.reset();
        ap_source.reset();
        if (!helper_owner.empty()) ++owner_generation;
        helper_owner = std::move(owner);
    }
    std::uint32_t helper_uid{};
    // The helper incarnation (unique name) that last reconciled `reconciled_set` successfully.
    std::string reconciled_owner;
    std::vector<PeerIdentity> reconciled_set;
    std::uint64_t reconciled_result{};
    core::Result<std::uint64_t> reconcile(const std::vector<PeerIdentity>& approved, bool force, Clock::time_point until) {
        if (approved.size() > SystemHelper::kMaxApprovedBonds) return Error{ErrorCode::invalid_argument};
        bus.deadline(until);
        const auto owner = bus.get_name_owner(ipc::BusName{kBusName});
        if (!owner) { reconciled_owner.clear(); return Error{Clock::now() >= until ? ErrorCode::timeout : ErrorCode::helper_unavailable}; }
        if (!force && owner.value().value == reconciled_owner && approved == reconciled_set && !(reconciled_result >> 32))
            return reconciled_result;
        reconciled_owner.clear();
        // A new helper incarnation holds none of the old one's grants; adopt it here (rpc() would
        // refuse the first call after an owner change) once the UID check in rpc() passes.
        if (!helper_owner.empty() && helper_owner != owner.value().value) {
            const auto uid = bus.get_connection_unix_uid(owner.value());
            if (!uid || uid.value() != helper_uid) return Error{ErrorCode::helper_rejected};
            replace_owner(owner.value().value);
        }
        // Only exact BlueZ addresses can name a helper bond; any other stored wireless identity
        // (never produced by the helper) matches nothing, so leaving it out changes nothing,
        // whereas sending it would make the helper refuse the whole set.
        std::vector<std::pair<std::string, std::string>> entries;
        entries.reserve(approved.size());
        for (const auto& peer : approved)
            if (exact_address(peer.address) && exact_address(peer.adapter)) entries.emplace_back(peer.address, peer.adapter);
        MessageWriter writer;
        writer.put_string_pairs(entries);
        const auto result = rpc("ReconcileBondsV1", "a(ss)", writer, until);
        if (!result) return result.error();
        reconciled_owner = helper_owner;
        reconciled_set = approved;
        reconciled_result = result.value();
        return result.value();
    }
    Impl(BusConnection connection, trust::ApprovedPhoneStore& approvals)
        : bus(std::move(connection)), store(approvals) {}
    static bool exact_address(const std::string& value) {
        if (value.size() != 17) return false;
        for (std::size_t i = 0; i < value.size(); ++i) {
            const char c = value[i];
            if (i % 3 == 2 ? c != ':' : !((c >= '0' && c <= '9') || (c >= 'A' && c <= 'F'))) return false;
        }
        return true;
    }
    // The reply a 1.5 helper gives to a member it does not know: a "ut" method return of exactly
    // (1002, 0). A helper that knows a poll member answers it as "utss", errors included.
    static bool unknown_member_reply(const ParsedMessage& reply) {
        if (reply.type != MessageType::method_return || reply.signature != "ut") return false;
        Cursor body{reply.body};
        const auto error = body.read_u32();
        const auto value = body.read_u64();
        return error && value && error.value() == static_cast<std::uint32_t>(ErrorCode::helper_protocol_mismatch) &&
               !value.value() && body.done();
    }
    // All transaction helpers require mutex ownership, including failure cleanup.
    core::Result<std::uint64_t> rpc(const char* member, const char* signature, MessageWriter writer,
                                    Clock::time_point until, ObservedPeer* observed = nullptr,
                                    HandoffFailure* failure = nullptr, ApSnapshot* snapshot = nullptr,
                                    PairingComparison* comparison = nullptr, bool* unknown_member = nullptr) {
        const auto started = Clock::now();
        if (started >= until) return Error{ErrorCode::timeout};
        const auto unavailable = [&](const char* stage, Error cause) {
            const std::string_view operation{member};
            if (operation == "RevokeAP1" || operation == "RevokePeerV1" || operation == "Invalidate") {
                const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started);
                const auto error = to_string(cause.code());
                log_revocation_failure("system-helper client: %s: %s failed (%.*s, %lld ms)", member, stage,
                                       static_cast<int>(error.size()), error.data(),
                                       static_cast<long long>(elapsed.count()));
            }
            return Error{ErrorCode::helper_unavailable};
        };
        bus.deadline(until);
        // These daemon answers are only meaningful because the socket itself was
        // authenticated at connect (#89 L12): BusConnection refused any endpoint
        // whose kernel-reported owner (SO_PEERCRED) is not root for the system
        // bus, or this UID/root for private buses, and any SASL GUID mismatch.
        const auto owner = bus.get_name_owner(ipc::BusName{kBusName});
        if (!owner) return Clock::now() >= until ? Error{ErrorCode::timeout} : unavailable("owner lookup", owner.error());
        const auto uid = bus.get_connection_unix_uid(owner.value());
        if (!uid || uid.value() != helper_uid) {
            replace_owner({});
            return Error{Clock::now() >= until ? ErrorCode::timeout : ErrorCode::helper_rejected};
        }
        if (!helper_owner.empty() && helper_owner != owner.value().value) {
            replace_owner(owner.value().value);
            return Error{ErrorCode::helper_rejected};
        }
        helper_owner = owner.value().value;
        writer.destination(owner.value().value).path(kObjectPath).interface_name(kInterface)
              .member(member).body_signature(signature);
        const auto serial = bus.send_message(MessageType::method_call, writer);
        if (!serial) return Clock::now() >= until ? Error{ErrorCode::timeout} : unavailable("request send", serial.error());
        auto reply = bus.await_reply(serial.value(), owner.value(), snapshot != nullptr);
        if (!reply) return Clock::now() >= until ? Error{ErrorCode::timeout} : unavailable("reply read", reply.error());
        const core::SecretScope wipe_body{reply.value().body, snapshot != nullptr};
        if (Clock::now() >= until) return Error{ErrorCode::timeout};
        if (unknown_member) *unknown_member = unknown_member_reply(reply.value());
        if (reply.value().type != MessageType::method_return || reply.value().signature !=
            (comparison ? "utuss" : snapshot ? "utssssut" : failure ? "utssu" : observed ? "utss" : "ut"))
            return Error{ErrorCode::helper_protocol_mismatch};
        Cursor body{reply.value().body};
        const auto error = body.read_u32();
        const auto value = body.read_u64();
        if (!error || !value) return Error{ErrorCode::helper_protocol_mismatch};
        if (comparison) {
            const auto number = body.read_u32();
            const auto address = body.read_string(); const auto adapter = body.read_string();
            if (!number || number.value() > 999999 || !address || !adapter ||
                address.value().size() > 64 || adapter.value().size() > 64)
                return Error{ErrorCode::helper_protocol_mismatch};
            *comparison = PairingComparison{value.value(), number.value(), {address.value(), adapter.value()}};
        }
        if (observed) {
            const auto address = body.read_string();
            const auto adapter = body.read_string();
            if (!address || !adapter || address.value().size() > 64 || adapter.value().size() > 64)
                return Error{ErrorCode::helper_protocol_mismatch};
            *observed = ObservedPeer{value.value(), {address.value(), adapter.value()}};
        }
        if (failure) {
            const auto code = body.read_u32();
            if (!code || code.value() > static_cast<std::uint32_t>(HandoffFailure::rebind)) return Error{ErrorCode::helper_protocol_mismatch};
            *failure = static_cast<HandoffFailure>(code.value());
        }
        if (snapshot) {
            const auto ssid = body.read_string_view(); const auto password = body.read_string_view();
            const auto bssid = body.read_string_view(); const auto ip = body.read_string_view();
            const auto port = body.read_u32(); const auto generation = body.read_u64();
            if (!ssid || !password || !bssid || !ip || !port || !generation || ssid.value().size() > 32 ||
                password.value().size() > kWpa2PassphraseMax || bssid.value().size() > 17 || ip.value().size() > 15)
                return Error{ErrorCode::helper_protocol_mismatch};
            if (error.value() == 0) {
                if (ssid.value().empty() || password.value().size() < kWpa2PassphraseMin || bssid.value().size() != 17 ||
                    ip.value().empty() || port.value() < 1024 || port.value() > 65535 || !generation.value())
                    return Error{ErrorCode::helper_protocol_mismatch};
                *snapshot = ApSnapshot{{ssid.value(), password.value(), bssid.value(), ip.value(), port.value(), generation.value()}};
            } else if (!ssid.value().empty() || !password.value().empty() || !bssid.value().empty() ||
                       !ip.value().empty() || port.value() || generation.value()) return Error{ErrorCode::helper_protocol_mismatch};
        }
        if (!body.done()) return Error{ErrorCode::helper_protocol_mismatch};
        switch (error.value()) {
        case 0: return value.value();
        case 1000: return unavailable("helper operation", Error{ErrorCode::helper_unavailable});
        case 1001: return Error{ErrorCode::helper_rejected};
        case 1003:
            (void)unavailable("helper operation", Error{ErrorCode::helper_revocation_pending});
            return Error{ErrorCode::helper_revocation_pending};
        default: return Error{ErrorCode::helper_protocol_mismatch};
        }
    }
    core::Result<State> execute(Invocation invocation, Clock::time_point until) {
        const auto [action, channel, grant] = invocation;
        MessageWriter writer;
        writer.put_u32(static_cast<std::uint32_t>(action)).put_u32(channel).put_u64(grant);
        const auto result = rpc("Execute", "uut", writer, until);
        if (!result) return result.error();
        if (result.value() > static_cast<std::uint64_t>(State::unavailable))
            return Error{ErrorCode::helper_protocol_mismatch};
        return static_cast<State>(result.value());
    }
    core::Result<void> invalidate_locked(Source source, Clock::time_point until) {
        if (ap_source && (!source.generation || source.generation == ap_source->generation) &&
            (!source.confirmation || source.confirmation == ap_source->confirmation)) ap_source.reset();
        if (active_source && (!source.generation || source.generation == active_source->generation) &&
            (!source.confirmation || source.confirmation == active_source->confirmation)) active_source.reset();
        std::erase_if(pending, [source](const Pending& p) {
            return (!source.generation || p.source.generation == source.generation) &&
                   (!source.confirmation || p.source.confirmation == source.confirmation);
        });
        MessageWriter writer;
        writer.put_u64(source.generation).put_u64(source.confirmation);
        const auto result = rpc("Invalidate", "tt", writer, until);
        return result ? core::Result<void>{} : core::Result<void>{result.error()};
    }
    // Pairing cancellation: bounded, and a failure is reported so the caller
    // can track and retry the retirement.
    core::Result<void> invalidate(Source source) {
        const auto until = Clock::now() + std::chrono::milliseconds(500);
        std::unique_lock lock{mutex, std::defer_lock};
        if (!lock.try_lock_until(until)) return Error{ErrorCode::timeout};
        return invalidate_locked(source, until);
    }
    // Consumer teardown: local authority must always be cleared, so wait for an
    // in-flight call to release the lock instead of giving up after 500 ms.
    void invalidate_for_teardown(Source source) {
        const std::lock_guard lock{mutex};
        (void)invalidate_locked(source, Clock::now() + std::chrono::milliseconds(500));
    }
    core::Result<ObservedPeer> observe(Clock::time_point until) {
        ObservedPeer peer;
        const auto polled = rpc("PollPeerV1", "", {}, until, &peer);
        if (!polled) return polled.error();
        if (!peer.handle) return Error{ErrorCode::helper_rejected};
        return peer;
    }
    // PollNamedPeerV1 (1.6.0, #244): the helper observes only the named phone, whatever else is
    // bonded or connected. Only the exact answer a 1.5 helper gives to an unknown member falls back
    // to PollPeerV1, whose answer the caller still compares with the named phone. Any other
    // failure, a malformed 1.6 reply included, is final.
    core::Result<ObservedPeer> observe_named(const PeerIdentity& named, Clock::time_point until) {
        ObservedPeer peer;
        MessageWriter writer;
        writer.put_string(named.address).put_string(named.adapter);
        bool unknown_member = false;
        const auto polled = rpc("PollNamedPeerV1", "ss", writer, until, &peer, nullptr, nullptr, nullptr, &unknown_member);
        if (unknown_member) return observe(until);
        if (!polled) return polled.error();
        if (!peer.handle) return Error{ErrorCode::helper_rejected};
        return peer;
    }
    // Whether the helper admits this approved phone. A 1.6 helper hands out an observation of an
    // admitted phone, and answers success with no handle and no identity for any other. Also false:
    // an exact unknown-member reply, because a 1.5 helper cannot say. Every failure, a refusal (1001)
    // included, is returned: it says nothing about the phone.
    core::Result<bool> admits(const PeerIdentity& named, Clock::time_point until) {
        // No helper names a bond by any other spelling, so none can be admitted.
        if (!exact_address(named.address) || !exact_address(named.adapter)) return false;
        ObservedPeer peer;
        MessageWriter writer;
        writer.put_string(named.address).put_string(named.adapter);
        bool unknown_member = false;
        const auto polled = rpc("PollNamedPeerV1", "ss", writer, until, &peer, nullptr, nullptr, nullptr, &unknown_member);
        if (unknown_member) return false;
        if (!polled) return polled.error();
        if (peer.identity != (peer.handle ? named : PeerIdentity{})) return Error{ErrorCode::helper_protocol_mismatch};
        return peer.handle != 0;
    }
    core::Result<void> revoke(const PeerIdentity& identity, Clock::time_point until) {
        MessageWriter writer;
        writer.put_string(identity.address).put_string(identity.adapter);
        const auto result = rpc("RevokePeerV1", "ss", writer, until);
        return result ? core::Result<void>{} : core::Result<void>{result.error()};
    }
};
}
