// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <aa/core/Ids.hpp>
#include <aa/core/Result.hpp>
#include <aa/helper/ObservedPeer.hpp>
#include <aa/helper/PairingComparison.hpp>
#include <aa/trust/Identity.hpp>
#include <cstddef>
#include <optional>
#include <type_traits>
#include <vector>

namespace aa::helper {
// Captured on the store owner before deletion; never changed during retries.
// PhoneId{} denotes failed-approval source retirement only (AP complete, no
// bond leg); the captured wireless identity still blocks pairing during retry.
struct RevocationV1 final {
    core::PhoneId phone;
    trust::TransportIdentity identity;
};
inline std::optional<PeerIdentity> revocation_peer(const RevocationV1& snapshot) {
    return std::visit([](const auto& identity) -> std::optional<PeerIdentity> {
        using T = std::decay_t<decltype(identity)>;
        if constexpr (std::is_same_v<T, trust::WirelessIdentity>) {
            return PeerIdentity{identity.bond_address, identity.adapter};
        } else {
            static_assert(std::is_same_v<T, trust::WiredIdentity> || std::is_same_v<T, trust::OpaqueIdentity>);
            return std::nullopt;
        }
    }, snapshot.identity);
}
enum class RevocationLeg { pending, complete };
struct RetirementSource final {
    core::ConsumerId generation;
    core::PairingRequestId request;
    friend bool operator==(const RetirementSource&, const RetirementSource&) = default;
};
struct RevocationProgress final {
    RevocationLeg ap{RevocationLeg::pending};
    std::optional<RevocationLeg> bond;
    std::vector<RetirementSource> retirements;
    bool complete() const {
        return retirements.empty() && ap == RevocationLeg::complete && (!bond || *bond == RevocationLeg::complete);
    }
};
struct RevocationAttempt final {
    core::Result<void> ap{Error{ErrorCode::helper_unavailable}};
    std::optional<core::Result<void>> bond;
    std::size_t retired{}; // Acknowledged prefix of the supplied pending retirements.
    core::Result<void> retirement{Error{ErrorCode::helper_unavailable}};
};
// Called only by the receiver's control authorization boundary, before trust
// approval is persisted. A failed confirmation must never grant admission.
// This is not an externally dispatched session method.
class Confirmation {
public:
    virtual ~Confirmation() = default;
    virtual bool requires_comparison() const { return false; }
    // Verification only; records nothing in the helper.
    virtual core::Result<bool> bond_confirmed(core::ConsumerId, core::PairingRequestId) {
        return Error{ErrorCode::helper_rejected};
    }
    // The helper marks the verified bond provisional (not admitted, cleanup obligation kept).
    // Called only after every receiver-side check passed; a later failure must retire the bond
    // through tracked revocation.
    virtual core::Result<void> bond_acknowledged(core::ConsumerId, core::PairingRequestId) {
        return Error{ErrorCode::helper_rejected};
    }
    // The helper admits the provisional bond. Called only after the receiver's durable trust
    // write; a failure must retract that approval (the bond is not admitted).
    virtual core::Result<void> bond_committed(core::ConsumerId, core::PairingRequestId) {
        return Error{ErrorCode::helper_rejected};
    }
    // Bond reconciliation (docs/enrolment-ordering.md): the receiver's trust store is the single
    // authority and the helper's bond files are its reconciled cache. reconciles() is false for a
    // confirmation without a bond-managing helper; ControlService then never calls reconcile_bonds.
    virtual bool reconciles() const { return false; }
    // Sends the approved wireless identities (at most 256). force=false may skip the exchange when
    // this helper incarnation already reconciled exactly this set. Low 32 bits of the value: approved
    // identities the helper left unadmitted; bit 32: an open enrolment window was left alone.
    virtual core::Result<std::uint64_t> reconcile_bonds(const std::vector<PeerIdentity>&, bool /*force*/) {
        return Error{ErrorCode::helper_protocol_mismatch};
    }
    virtual core::Result<PairingComparison> comparison(core::ConsumerId, core::PairingRequestId) {
        return Error{ErrorCode::helper_rejected};
    }
    virtual core::Result<void> respond_comparison(core::ConsumerId, core::PairingRequestId, ComparisonResponse) {
        return Error{ErrorCode::helper_rejected};
    }
    virtual core::Result<void> confirmed(core::ConsumerId generation,
                                         core::PairingRequestId source) = 0;
    // Success acknowledges source retirement; failure must remain retryable.
    virtual core::Result<void> cancel(core::ConsumerId generation, core::PairingRequestId source) = 0;
    virtual void teardown(core::ConsumerId generation) = 0;
    // One <=1000ms attempt, including mutex acquisition and associated cleanup.
    // Completed legs report success without another privileged request.
    virtual RevocationAttempt forgotten_v1(const RevocationV1&, const RevocationProgress&) = 0;
    virtual core::Result<std::optional<PeerIdentity>> prepare(core::ConsumerId, core::PairingRequestId) {
        return std::optional<PeerIdentity>{};
    }
    // Managed adoption of an infotainment-paired bond (docs/resource-handoff.md §4.2).
    virtual core::Result<std::uint64_t> prepare_adopt(core::ConsumerId, core::PairingRequestId,
                                                      const PeerIdentity&) {
        return Error{ErrorCode::helper_rejected};
    }
    virtual core::Result<void> provisional_adopt(core::ConsumerId, core::PairingRequestId, std::uint64_t) {
        return Error{ErrorCode::helper_rejected};
    }
    virtual core::Result<void> commit_adopt(core::ConsumerId, core::PairingRequestId,
                                            std::uint64_t, std::uint64_t) {
        return Error{ErrorCode::helper_rejected};
    }
    virtual core::Result<void> abort_adopt(core::ConsumerId, core::PairingRequestId, std::uint64_t) {
        return {};
    }
    virtual core::Result<bool> adopt_committed(const PeerIdentity&) {
        return Error{ErrorCode::helper_rejected};
    }
};
} // namespace aa::helper
