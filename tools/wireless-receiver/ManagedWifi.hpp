// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/helper/BusClient.hpp>
#include <aa/ipc/ResourceGrants.hpp>
#include <future>

namespace aa::wireless_receiver {

// Only the supervisor thread touches grants. The helper serializes all RPCs
// (including handoff) and the NM worker serializes the final credential send,
// activation, teardown and inspection. Never wait for proof on the wired loop.
class ManagedWifi final : public ipc::ResourceProofHooks {
    using Clock = ipc::ResourceGrantCore::Clock;
    using Fence = ipc::OperationFence;
    using Baseline = helper::ApBaseline;
    static constexpr auto wifi = ipc::ResourceKind::wifi;

public:
    explicit ManagedWifi(helper::BusClient& helper)
        : helper_(helper), owner_generation_(helper.owner_generation()) {}

    bool handles(ipc::ResourceKind kind) const override { return kind == wifi; }

    ipc::RetireOutcome begin_retire(const Fence&, std::string_view) override {
        // May run inside a TCP checkpoint. Unwind and close the link before
        // issuing release_ap. The core owns the current proof fence, including
        // when a revoke supersedes session-end cleanup.
        next_probe_ = {};
        return ipc::RetireOutcome::pending;
    }

    void retire_late_effect(const Fence& fence) override {
        // An old completion must never tear down a newer AP.
        if (use_ == fence) release_needed_ = true;
    }

    [[nodiscard]] bool in_use() const { return use_.has_value(); }

    core::Result<helper::Source> begin(ipc::ResourceGrantCore& grants, core::ConsumerId owner) {
        if (use_ || !grants.permits_session(wifi, owner))
            return Error{ErrorCode::session_illegal_transition};
        if (probe_.valid()) (void)probe_.get(); // Drain the idle sample before issuing a new effect.
        // Recheck after named reconnect, which can adopt a new helper owner.
        // Never activate against the previous owner's baseline.
        const auto baseline = helper_.ap_baseline();
        if (!baseline || owner_generation_ != helper_.owner_generation()) {
            lost(grants, "helper_unavailable");
            return Error{ErrorCode::helper_unavailable};
        }
        if (baseline.value() == Baseline::pending) {
            return Error{ErrorCode::timeout};
        }
        if (baseline.value() != Baseline::clean) {
            lost(grants, baseline.value() == Baseline::quarantine ? "quarantine" : "helper_unavailable");
            return Error{ErrorCode::helper_unavailable};
        }
        const auto fence = grants.begin_acquire(wifi, Clock::now());
        if (!fence) return fence.error();
        use_ = fence.value();
        release_needed_ = true;
        return source();
    }

    void activation_failed(ipc::ResourceGrantCore& grants) {
        const auto cause = helper_.ap_baseline();
        if (!cause) lost(grants, "helper_unavailable");
        else lost(grants, cause.value() == Baseline::busy ? "hardware_busy" : "hardware_lost");
    }

    bool activated(ipc::ResourceGrantCore& grants) {
        return use_ && grants.confirm_acquired(*use_, Clock::now());
    }

    // A failed attempt ends this StartSession. Reusing the AP on a retry
    // would bypass the required proof and fresh credential generation.
    void lost(ipc::ResourceGrantCore& grants, std::string_view reason) {
        grants.report_hardware_lost(wifi, reason, Clock::now());
        if (reason == "helper_unavailable" || reason == "quarantine") {
            if (const auto fence = grants.pending_retire_fence(wifi))
                (void)grants.report_proof(*fence, false, reason, Clock::now());
        }
    }

    void monitor(ipc::ResourceGrantCore& grants) {
        if (!use_ || grants.state_of(wifi) != ipc::ResourceState::active ||
            grants.pending_retire_fence(wifi)) return;
        if (status_.valid()) {
            if (status_.wait_for(std::chrono::seconds{0}) != std::future_status::ready) return;
            const auto result = status_.get();
            if (!result || result.value() != helper::State::active)
                lost(grants, result ? "hardware_lost" : "helper_unavailable");
        } else if (Clock::now() >= next_status_) {
            next_status_ = Clock::now() + std::chrono::milliseconds{500};
            status_ = std::async(std::launch::async, [this] { return helper_.status(helper::Action::ap_status); });
        }
    }

    // Called only after the listener, transport and handoff coordinator stop.
    void stopped(ipc::ResourceGrantCore& grants) {
        if (status_.valid()) (void)status_.get();
        if (use_ && !grants.pending_retire_fence(wifi))
            (void)grants.end_use(*use_, Clock::now());
        poll(grants);
    }

    // Supervisor only, outside run_wireless. Never consume a result against
    // any fence other than the one that issued the read.
    void poll(ipc::ResourceGrantCore& grants) {
        const auto now = Clock::now();
        grants.poll_deadlines(now);
        // The other radio or bond reconciliation may have observed the
        // restart first. Invalidate idle grants and outstanding samples too.
        const auto generation = helper_.owner_generation();
        if (owner_generation_ != generation) {
            owner_generation_ = generation;
            lost(grants, "helper_unavailable");
            next_probe_ = {};
        }
        const auto fence = grants.pending_retire_fence(wifi);
        if (probe_.valid()) {
            if (probe_.wait_for(std::chrono::seconds{0}) != std::future_status::ready) return;
            const auto result = probe_.get();
            // A superseding revoke still needs a failed release retried.
            // A late acquisition also requires a new release before proof.
            if (!result) release_needed_ = true;
            if (probe_generation_ != helper_.owner_generation() ||
                fence != probing_ || (release_needed_ && result)) return;
            if (!fence) {
                // Idle/granted health check. A missing proof owner invalidates
                // the previous baseline even before a phone is selected.
                if (result == Baseline::pending) {
                    next_probe_ = now + std::chrono::milliseconds{200};
                    return;
                }
                if (result != Baseline::clean && !use_)
                    lost(grants, result == Baseline::quarantine ? "quarantine" : "helper_unavailable");
                return;
            }
            if (!result) {
                (void)grants.report_proof(*fence, false, "helper_unavailable", now);
            } else if (result == Baseline::clean) {
                if (grants.report_proof(*fence, true, {}, now)) use_.reset();
            } else if (result != Baseline::pending) {
                const auto reason = result == Baseline::quarantine ? "quarantine" : "helper_unavailable";
                (void)grants.report_proof(*fence, false, reason, now);
            }
            return;
        }
        if (now < next_probe_ || (!fence && use_)) return;
        next_probe_ = now + (fence ? std::chrono::milliseconds{200} : std::chrono::milliseconds{2000});
        const auto release = release_needed_ ? std::optional{source()} : std::nullopt;
        release_needed_ = false;
        probing_ = fence;
        probe_generation_ = generation;
        probe_ = std::async(std::launch::async, [this, release]() -> std::optional<Baseline> {
            if (release && !helper_.release_ap(*release)) return std::nullopt;
            const auto proof = helper_.ap_baseline();
            return proof ? proof.value() : Baseline::unavailable;
        });
    }

private:
    helper::Source source() const { return {use_->grant.registration.value, use_->operation}; }
    helper::BusClient& helper_;
    std::uint64_t owner_generation_, probe_generation_{};
    std::optional<Fence> use_, probing_;
    bool release_needed_{};
    Clock::time_point next_probe_{}, next_status_{};
    // nullopt means release itself failed and must be retried.
    std::future<std::optional<Baseline>> probe_;
    std::future<core::Result<helper::State>> status_;
};
} // namespace aa::wireless_receiver
