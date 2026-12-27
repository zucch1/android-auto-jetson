// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Confirms the way a real client must (#90): the answer can be "pending" on any
// host whose disk takes longer than the reply budget, and the result then
// follows. For tests that write a real store but are not about a slow disk.

#include <aa/ipc/ControlService.hpp>
#include <aa/trust/PairingPolicy.hpp>

#include <gtest/gtest.h>

#include <chrono>
#include <string>
#include <thread>
#include <utility>

namespace aa::trust::test {

// Only so that a hung write fails the test instead of the whole run.
inline constexpr std::chrono::seconds kSettleGuard{60};

inline void settle(ipc::ControlService& service) {
    const auto until = std::chrono::steady_clock::now() + kSettleGuard;
    while (service.approval_pending() && std::chrono::steady_clock::now() < until) {
        std::this_thread::sleep_for(std::chrono::milliseconds{2});
        service.refresh_consumer_owner();
    }
    EXPECT_FALSE(service.approval_pending()) << "the approval was never written";
}

[[nodiscard]] inline core::Result<void> confirm_settled(ipc::ControlService& service, const ipc::BusName& caller,
                                                        core::PairingRequestId request) {
    const auto confirmed = service.confirm_phone_pairing(caller, request);
    if (confirmed || confirmed.error().code() != ErrorCode::trust_approval_pending) return confirmed;
    settle(service);
    const auto outcome = service.recorded_pairing_outcome(request).value_or("");
    if (outcome == "approved") return {};
    if (outcome == "failed") return Error{ErrorCode::trust_store_io};
    if (outcome == "expired") return Error{ErrorCode::session_pairing_timeout};
    return Error{ErrorCode::trust_store_not_durable};
}

[[nodiscard]] inline core::Result<core::PhoneId> confirm_settled(PairingPolicy& policy, core::PairingRequestId request) {
    const auto until = std::chrono::steady_clock::now() + kSettleGuard;
    auto confirmed = policy.pairing_confirmed(request);
    while (!confirmed && confirmed.error().code() == ErrorCode::trust_approval_pending &&
           std::chrono::steady_clock::now() < until) {
        std::this_thread::sleep_for(std::chrono::milliseconds{2});
        confirmed = policy.poll_approval();
    }
    return confirmed;
}

// The same over D-Bus. call(member) sends the request id and returns the error
// name (empty for a normal reply) and the string in the reply, if any. Returns
// the outcome, or the name of the error that refused the confirm.
template <class Call>
[[nodiscard]] std::string confirm_over_bus(const Call& call) {
    const auto until = std::chrono::steady_clock::now() + kSettleGuard;
    if (const auto [error, unused] = call("ConfirmPhonePairing"); error.empty()) return "approved";
    else if (!error.ends_with(".Error.ApprovalPending")) return error;
    while (std::chrono::steady_clock::now() < until) {
        const auto [error, outcome] = call("GetPairingOutcome");
        if (!error.empty()) return error;
        if (outcome != "pending") return outcome;
        std::this_thread::sleep_for(std::chrono::milliseconds{5});
    }
    return "pending";
}

} // namespace aa::trust::test
