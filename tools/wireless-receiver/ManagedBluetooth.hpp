// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/helper/BusClient.hpp>
#include <aa/ipc/ResourceGrants.hpp>
#include <future>

namespace aa::wireless_receiver {

// Only the supervisor thread touches grants. Follows the ManagedWifi pattern
// (docs/resource-handoff.md §2.3, §4.2): proofs are fenced to the specific
// retirement, "pending" stays pending until the next poll, and only real state
// changes invalidate a proof.
class ManagedBluetooth final : public ipc::ResourceProofHooks {
    using Clock = ipc::ResourceGrantCore::Clock;
    using Fence = ipc::OperationFence;
    using Baseline = helper::BluetoothBaseline;
    static constexpr auto bluetooth = ipc::ResourceKind::bluetooth;

public:
    explicit ManagedBluetooth(helper::BusClient& helper) : helper_(helper) {}

    bool handles(ipc::ResourceKind kind) const override { return kind == bluetooth; }

    ipc::RetireOutcome begin_retire(const Fence&, std::string_view) override {
        // May run inside a TCP checkpoint. Unwind the wireless link and stop
        // handoff before unregistering the BlueZ AA profile.
        next_probe_ = {};
        return ipc::RetireOutcome::pending;
    }

    void retire_late_effect(const Fence& fence) override {
        // An old completion must never unregister a newer profile hold.
        if (use_ == fence) unregister_needed_ = true;
    }

    [[nodiscard]] bool in_use() const { return use_.has_value(); }

    core::Result<void> begin(ipc::ResourceGrantCore& grants, core::ConsumerId owner) {
        if (use_ || !grants.permits_session(bluetooth, owner))
            return Error{ErrorCode::session_illegal_transition};
        if (probe_.valid()) (void)probe_.get(); // Drain idle sample before issuing a new effect.
        const auto baseline = helper_.bluetooth_baseline();
        if (!baseline) {
            lost(grants, "helper_unavailable");
            return Error{ErrorCode::helper_unavailable};
        }
        if (baseline.value() == Baseline::pending) {
            return Error{ErrorCode::timeout};
        }
        if (baseline.value() != Baseline::clean) {
            lost(grants, "helper_unavailable");
            return Error{ErrorCode::helper_unavailable};
        }
        const auto fence = grants.begin_acquire(bluetooth, Clock::now());
        if (!fence) return fence.error();
        use_ = fence.value();
        unregister_needed_ = true;
        const auto registered = helper_.register_profile();
        if (!registered) {
            lost(grants, "helper_unavailable");
            return registered.error();
        }
        if (registered.value() != helper::State::active) {
            lost(grants, "hardware_lost");
            return Error{ErrorCode::helper_unavailable};
        }
        if (!grants.confirm_acquired(*use_, Clock::now()))
            return Error{ErrorCode::session_illegal_transition};
        return {};
    }

    void lost(ipc::ResourceGrantCore& grants, std::string_view reason) {
        grants.report_hardware_lost(bluetooth, reason, Clock::now());
        if (reason == "helper_unavailable") {
            if (const auto fence = grants.pending_retire_fence(bluetooth))
                (void)grants.report_proof(*fence, false, reason, Clock::now());
        }
    }

    void monitor(ipc::ResourceGrantCore& grants) {
        if (!use_ || grants.state_of(bluetooth) != ipc::ResourceState::active ||
            grants.pending_retire_fence(bluetooth)) return;
        if (status_.valid()) {
            if (status_.wait_for(std::chrono::seconds{0}) != std::future_status::ready) return;
            const auto result = status_.get();
            if (!result || result.value() != helper::State::active)
                lost(grants, result ? "hardware_lost" : "helper_unavailable");
        } else if (Clock::now() >= next_status_) {
            next_status_ = Clock::now() + std::chrono::milliseconds{500};
            status_ = std::async(std::launch::async, [this] {
                return helper_.status(helper::Action::profile_status);
            });
        }
    }

    // Called only after the wireless link and handoff coordinator stop.
    void stopped(ipc::ResourceGrantCore& grants) {
        if (status_.valid()) (void)status_.get();
        if (use_ && !grants.pending_retire_fence(bluetooth))
            (void)grants.end_use(*use_, Clock::now());
        poll(grants);
    }

    // Supervisor only, outside run_wireless. Never consume a result against
    // any fence other than the one that issued the read.
    void poll(ipc::ResourceGrantCore& grants) {
        const auto now = Clock::now();
        grants.poll_deadlines(now);
        const auto fence = grants.pending_retire_fence(bluetooth);
        if (probe_.valid()) {
            if (probe_.wait_for(std::chrono::seconds{0}) != std::future_status::ready) return;
            const auto result = probe_.get();
            if (!result) unregister_needed_ = true;
            if (fence != probing_ || (unregister_needed_ && result)) return;
            if (!fence) {
                if (result == Baseline::pending) {
                    next_probe_ = now + std::chrono::milliseconds{200};
                    return;
                }
                if (result != Baseline::clean && !use_)
                    lost(grants, "helper_unavailable");
                return;
            }
            if (!result) {
                (void)grants.report_proof(*fence, false, "helper_unavailable", now);
            } else if (result == Baseline::clean) {
                if (grants.report_proof(*fence, true, {}, now)) use_.reset();
            } else if (result != Baseline::pending) {
                (void)grants.report_proof(*fence, false, "helper_unavailable", now);
            }
            return;
        }
        if (now < next_probe_ || (!fence && use_)) return;
        next_probe_ = now + (fence ? std::chrono::milliseconds{200} : std::chrono::milliseconds{2000});
        const bool need_unregister = unregister_needed_;
        unregister_needed_ = false;
        probing_ = fence;
        probe_ = std::async(std::launch::async, [this, need_unregister]() -> std::optional<Baseline> {
            if (need_unregister && !helper_.unregister_profile()) return std::nullopt;
            const auto proof = helper_.bluetooth_baseline();
            return proof ? proof.value() : Baseline::unavailable;
        });
    }

private:
    helper::BusClient& helper_;
    std::optional<Fence> use_, probing_;
    bool unregister_needed_{};
    Clock::time_point next_probe_{}, next_status_{};
    // nullopt means unregister_profile itself failed and must be retried.
    std::future<std::optional<Baseline>> probe_;
    std::future<core::Result<helper::State>> status_;
};

// Routes grant-core retirement hooks to per-resource managed backends.
class ManagedResourceHooks final : public ipc::ResourceProofHooks {
public:
    ManagedResourceHooks(ipc::ResourceProofHooks* wifi, ipc::ResourceProofHooks* bluetooth)
        : wifi_(wifi), bluetooth_(bluetooth) {}

    bool handles(ipc::ResourceKind kind) const override {
        return (wifi_ && wifi_->handles(kind)) || (bluetooth_ && bluetooth_->handles(kind));
    }

    ipc::RetireOutcome begin_retire(const ipc::OperationFence& fence,
                                    std::string_view reason) override {
        if (wifi_ && wifi_->handles(fence.grant.resource)) return wifi_->begin_retire(fence, reason);
        if (bluetooth_ && bluetooth_->handles(fence.grant.resource)) return bluetooth_->begin_retire(fence, reason);
        return ipc::RetireOutcome::released;
    }

    void retire_late_effect(const ipc::OperationFence& fence) override {
        if (wifi_ && wifi_->handles(fence.grant.resource)) wifi_->retire_late_effect(fence);
        if (bluetooth_ && bluetooth_->handles(fence.grant.resource)) bluetooth_->retire_late_effect(fence);
    }

private:
    ipc::ResourceProofHooks* wifi_{};
    ipc::ResourceProofHooks* bluetooth_{};
};

} // namespace aa::wireless_receiver
