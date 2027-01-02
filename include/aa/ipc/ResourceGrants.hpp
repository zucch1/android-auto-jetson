// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/config/InstallationMode.hpp>
#include <aa/core/Ids.hpp>
#include <aa/core/Result.hpp>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace aa::ipc {

// Deployment mode for hardware resource ownership (docs/resource-handoff.md §3.3).
// Row 3 defaults to standalone; managed mode is accepted only with an explicit
// test flag until row 10. Row 2 populates ResourceModePolicy from the mode file.
enum class ResourceMode : std::uint8_t { standalone, managed };

[[nodiscard]] constexpr std::string_view to_string(ResourceMode mode) noexcept {
    switch (mode) {
    case ResourceMode::standalone: return "standalone";
    case ResourceMode::managed: return "managed";
    }
    return "standalone";
}

// Resource mode policy populated from the row-2 installation mode source
// (include/aa/config/InstallationMode.hpp, tools/mode/mode.py).
struct ResourceModePolicy final {
    ResourceMode mode{ResourceMode::standalone};
    // Managed consumer well-known bus name provisioned in mode.conf (§2.4, §3.3).
    std::string allowed_consumer_name{};
};

// Maps a row-2 mode admission result to ResourceModePolicy.
[[nodiscard]] inline std::optional<ResourceModePolicy> resource_mode_from_admission(
    config::mode::Admission admission, std::string consumer = {}) {
    switch (admission) {
    case config::mode::Admission::standalone:
        return ResourceModePolicy{ResourceMode::standalone, {}};
    case config::mode::Admission::test:
        if (consumer.empty()) return std::nullopt;
        return ResourceModePolicy{ResourceMode::managed, std::move(consumer)};
    case config::mode::Admission::refuse:
        return std::nullopt;
    }
    return std::nullopt;
}

// Loads ResourceModePolicy directly from the row-2 mode.conf admission check.
[[nodiscard]] inline std::optional<ResourceModePolicy> load_resource_mode_policy(
    int etc_fd, uid_t owner, bool test, int& lease) {
    std::string consumer;
    const auto admission = config::mode::admit(etc_fd, owner, test, lease, &consumer);
    return resource_mode_from_admission(admission, std::move(consumer));
}

enum class ResourceKind : std::uint8_t { wifi = 0, bluetooth = 1, audio = 2, screen = 3 };

inline constexpr std::array<ResourceKind, 4> kAllResources{
    ResourceKind::wifi, ResourceKind::bluetooth, ResourceKind::audio, ResourceKind::screen};

[[nodiscard]] constexpr std::string_view to_string(ResourceKind kind) noexcept {
    switch (kind) {
    case ResourceKind::wifi: return "wifi";
    case ResourceKind::bluetooth: return "bluetooth";
    case ResourceKind::audio: return "audio";
    case ResourceKind::screen: return "screen";
    }
    return "unknown";
}

[[nodiscard]] constexpr std::optional<ResourceKind> parse_resource_kind(std::string_view name) noexcept {
    if (name == "wifi") return ResourceKind::wifi;
    if (name == "bluetooth") return ResourceKind::bluetooth;
    if (name == "audio") return ResourceKind::audio;
    if (name == "screen") return ResourceKind::screen;
    return std::nullopt;
}

// Resource lifecycle states (docs/resource-handoff.md §2.2).
enum class ResourceState : std::uint8_t {
    idle,
    wanted,
    refused,
    granted,
    acquiring,
    active,
    revoking,
    unproven,
    released,
};

[[nodiscard]] constexpr std::string_view to_string(ResourceState state) noexcept {
    switch (state) {
    case ResourceState::idle: return "idle";
    case ResourceState::wanted: return "wanted";
    case ResourceState::refused: return "refused";
    case ResourceState::granted: return "granted";
    case ResourceState::acquiring: return "acquiring";
    case ResourceState::active: return "active";
    case ResourceState::revoking: return "revoking";
    case ResourceState::unproven: return "unproven";
    case ResourceState::released: return "released";
    }
    return "unknown";
}

// Closed, identifier-free reason sets (docs/resource-handoff.md §2.6).
[[nodiscard]] bool is_refusal_reason(std::string_view reason) noexcept;
[[nodiscard]] bool is_revocation_reason(std::string_view reason) noexcept;
[[nodiscard]] bool is_release_or_unproven_reason(std::string_view reason) noexcept;

// G1 grant identity tuple: (receiver incarnation, registration, resource, number).
struct GrantFence final {
    std::uint64_t incarnation{};
    core::ConsumerId registration{};
    ResourceKind resource{ResourceKind::wifi};
    std::uint64_t grant{};

    [[nodiscard]] friend constexpr bool operator==(const GrantFence&,
                                                   const GrantFence&) noexcept = default;
};

// G2 in-flight operation fence: (incarnation, registration, resource, grant, operation).
struct OperationFence final {
    GrantFence grant{};
    std::uint64_t operation{};

    [[nodiscard]] friend constexpr bool operator==(const OperationFence&,
                                                   const OperationFence&) noexcept = default;
};

// Synchronous outcome returned by backend retirement hooks.
enum class RetireOutcome : std::uint8_t {
    released, // Backend cleanup is already proven synchronously.
    pending,  // Cleanup is running asynchronously; proof will arrive via report_proof().
    unproven, // Proof source is already lost; resource enters unproven immediately.
};

// Proof hooks for resource backends (rows 5–8) and host tests (row 3).
class ResourceProofHooks {
public:
    virtual ~ResourceProofHooks() = default;
    ResourceProofHooks() = default;
    ResourceProofHooks(const ResourceProofHooks&) = delete;
    ResourceProofHooks& operator=(const ResourceProofHooks&) = delete;
    ResourceProofHooks(ResourceProofHooks&&) = delete;
    ResourceProofHooks& operator=(ResourceProofHooks&&) = delete;

    // A backend may own only one resource. Preserve the core's default
    // retirement rules for the other resources.
    [[nodiscard]] virtual bool handles(ResourceKind) const { return true; }

    // Begin retiring a closing hold (G2). Fenced by the specific retirement
    // OperationFence (incarnation, registration, resource, grant, retire_op).
    // Must not acquire new hardware.
    [[nodiscard]] virtual RetireOutcome begin_retire(const OperationFence& fence,
                                                     std::string_view reason) = 0;

    // Called when a fenced in-flight operation completes late (G2).
    // Late completion changes no grant state and starts its own effect's cleanup.
    virtual void retire_late_effect(const OperationFence& fence) = 0;
};

// Typed change event emitted on state transitions (marshalled to ResourceChanged).
struct ResourceChangedEvent final {
    std::uint64_t incarnation{};
    core::ConsumerId registration{};
    ResourceKind resource{ResourceKind::wifi};
    std::uint64_t number{};
    ResourceState state{ResourceState::idle};
    std::string reason{};

    [[nodiscard]] friend bool operator==(const ResourceChangedEvent&,
                                         const ResourceChangedEvent&) noexcept = default;
};

// Pure grant-core state machine implementing rules G1–G8 (docs/resource-handoff.md §2).
// Threading: confined to the ControlService / session thread.
class ResourceGrantCore final {
public:
    using Clock = std::chrono::steady_clock;
    using EmitFn = std::function<void(const ResourceChangedEvent&)>;

    // Per resource, so a busy one can't push out another's last grants.
    static constexpr std::size_t kMaxHistoryPerRegistration = 64;
    static constexpr std::size_t kMaxTrackedRegistrations = 16;
    static constexpr std::uint32_t kDefaultRetireDeadlineMs = 5000;

    explicit ResourceGrantCore(std::uint64_t incarnation = 0,
                               ResourceProofHooks* hooks = nullptr,
                               EmitFn on_change = {});

    [[nodiscard]] static std::uint64_t generate_incarnation() noexcept;

    [[nodiscard]] std::uint64_t incarnation() const noexcept { return incarnation_; }
    [[nodiscard]] std::uint64_t barrier_generation() const noexcept { return barrier_generation_; }
    [[nodiscard]] bool barrier_raised() const noexcept { return barrier_raised_; }
    [[nodiscard]] ResourceState state_of(ResourceKind kind) const noexcept;
    [[nodiscard]] bool permits_session(ResourceKind kind, core::ConsumerId owner) const noexcept {
        const auto& s = slot(kind);
        return !barrier_raised_ && s.owner == owner && !s.use_cleanup_pending &&
               (s.state == ResourceState::granted || s.state == ResourceState::acquiring ||
                s.state == ResourceState::active);
    }

    void set_hooks(ResourceProofHooks* hooks) noexcept { hooks_ = hooks; }
    void set_emitter(EmitFn on_change) { on_change_ = std::move(on_change); }

    // D-Bus consumer methods (caller already authenticated as active registration).
    [[nodiscard]] std::map<std::string, std::string> get_resources(
        core::ConsumerId registration, Clock::time_point now, bool transport_active = false);

    [[nodiscard]] core::Result<std::uint64_t> grant_resource(
        core::ConsumerId registration, std::uint64_t incarnation, std::string_view resource,
        std::uint64_t want_id, std::uint64_t replaces,
        const std::map<std::string, std::string>& terms, Clock::time_point now);

    [[nodiscard]] core::Result<void> refuse_resource(
        core::ConsumerId registration, std::uint64_t incarnation, std::string_view resource,
        std::uint64_t want_id, std::string_view reason, Clock::time_point now);

    // Acknowledges revoke immediately (G2/G5) and returns current state map
    // (revoking, released, or unproven). Retries can only shorten the fixed
    // monotonic deadline and never extend it.
    [[nodiscard]] core::Result<std::map<std::string, std::string>> revoke_resource(
        core::ConsumerId registration, std::uint64_t incarnation, std::string_view resource,
        std::uint64_t number, std::uint32_t deadline_ms, std::string_view reason,
        Clock::time_point now);

    [[nodiscard]] core::Result<std::map<std::string, std::string>> get_grant(
        core::ConsumerId registration, std::uint64_t incarnation, std::string_view resource,
        std::uint64_t number, Clock::time_point now);

    // Revokes all live grants, raises (or retains) the barrier generation (G6),
    // shortens deadlines if smaller, and returns barrier + aggregate status.
    [[nodiscard]] core::Result<std::map<std::string, std::string>> release_all(
        core::ConsumerId registration, std::uint64_t incarnation, std::uint32_t deadline_ms,
        std::string_view reason, Clock::time_point now, bool transport_active = false);

    [[nodiscard]] core::Result<void> resume_grants(
        std::uint64_t incarnation, std::uint64_t barrier, Clock::time_point now);

    // 1.18.0 (#269, §4.4): confirm infotainment has retired decoder/GPU work
    // for an ended or revoked screen attachment generation.
    [[nodiscard]] core::Result<void> confirm_screen_retired(
        core::ConsumerId registration, std::uint64_t incarnation, std::uint64_t number,
        std::uint64_t attachment, Clock::time_point now);

    // Managed screen attachment lifecycle (§4.4). Attachments are serialized
    // with strictly increasing generations; a new attachment waits with the
    // gate closed until the retiring generation is proven retired by both the
    // receiver and infotainment (ConfirmScreenRetired).
    [[nodiscard]] std::uint64_t attach_screen(Clock::time_point now, std::uint64_t attachment = 0);
    void detach_screen(std::uint64_t attachment, Clock::time_point now);
    [[nodiscard]] bool try_activate_screen(core::ConsumerId registration, Clock::time_point now);
    void end_screen_session(Clock::time_point now);
    void report_screen_receiver_retired(Clock::time_point now);
    void set_screen_visible(bool visible) noexcept { screen_.visible = visible; }
    [[nodiscard]] bool screen_visible() const noexcept { return screen_.visible; }

    [[nodiscard]] bool screen_gate_open() const noexcept;
    [[nodiscard]] std::uint64_t screen_attached() const noexcept { return screen_.attached; }
    [[nodiscard]] std::uint64_t screen_active_attachment() const noexcept { return screen_.active_attachment; }
    [[nodiscard]] std::uint64_t screen_retiring_attachment() const noexcept { return screen_.retiring_attachment; }
    [[nodiscard]] std::uint64_t screen_retiring_grant() const noexcept { return screen_.retiring_grant; }

    // Lifecycle & proof hooks for receiver/backends and host tests.
    void poll_deadlines(Clock::time_point now);

    // Registration ended (unregister or owner loss): retire all live grants
    // with reason "registration_ended" and raise a fresh barrier generation.
    void on_registration_ended(core::ConsumerId registration, Clock::time_point now);

    // Startup/quarantine baseline reconciliation (§2.3): fenced by the slot's
    // current baseline OperationFence (from pending_retire_fence() or
    // report_baseline_quarantine()).
    [[nodiscard]] core::Result<void> report_baseline_clean(const OperationFence& fence);
    [[nodiscard]] core::Result<OperationFence> report_baseline_quarantine(ResourceKind kind);

    // Receiver needs a resource (idle|refused -> wanted with new want_id).
    [[nodiscard]] core::Result<std::uint64_t> request_resource(
        ResourceKind kind, core::ConsumerId registration, Clock::time_point now);

    // G2 fenced operation lifecycle.
    [[nodiscard]] core::Result<OperationFence> begin_acquire(
        ResourceKind kind, Clock::time_point now);
    // Returns true if the completion matched the live acquiring operation (moving
    // it to active) or is an idempotent duplicate of the currently active
    // operation; false if fenced (no state change, hooks_->retire_late_effect called).
    [[nodiscard]] bool confirm_acquired(const OperationFence& fence, Clock::time_point now);
    // Session ended while grant stays live (§2.2): starts retirement fenced by
    // the returned OperationFence and waits for correlated proof before the
    // next begin_acquire(). Fail-closed when no proof hooks are attached.
    // `reason` is what ResourceChanged(granted) says.
    [[nodiscard]] core::Result<OperationFence> end_use(const OperationFence& fence,
                                                       Clock::time_point now,
                                                       std::string_view reason = "session_ended");

    // Who holds or held this grant, as far as the history goes.
    [[nodiscard]] std::optional<core::ConsumerId> owner_of(ResourceKind kind,
                                                           std::uint64_t grant) const noexcept {
        return find_grant_owner(kind, grant);
    }

    // The currently awaited retirement or baseline-reconciliation OperationFence
    // for a resource in revoking, unproven, or use-cleanup-pending state.
    [[nodiscard]] std::optional<OperationFence> pending_retire_fence(
        ResourceKind kind) const noexcept;

    // Backend reports hardware lost / busy while holding a grant.
    // A "hardware_busy" failure during acquiring preserves the live grant and
    // returns to granted after correlated cleanup proof (§5).
    void report_hardware_lost(ResourceKind kind, std::string_view reason, Clock::time_point now);

    // Backend reports proof of cleanup (or proof source loss) correlated by the
    // exact retirement or baseline OperationFence.
    [[nodiscard]] core::Result<void> report_proof(
        const OperationFence& fence, bool clean,
        std::string_view reason, Clock::time_point now);

private:
    struct PendingReplacement final {
        core::ConsumerId registration{};
        std::uint64_t grant{};
        std::map<std::string, std::string> terms{};
    };

    struct RetiredGrant final {
        core::ConsumerId registration{};
        ResourceKind resource{ResourceKind::wifi};
        std::uint64_t grant{};
        ResourceState final_state{ResourceState::released};
        std::string reason{};
    };

    struct Slot final {
        ResourceKind kind{ResourceKind::wifi};
        // Every resource starts unproven until its proof owner reports a clean
        // baseline for this incarnation (§2.3).
        ResourceState state{ResourceState::unproven};
        core::ConsumerId owner{};
        std::uint64_t grant{};
        std::uint64_t next_grant{1};
        std::uint64_t want_id{};
        std::uint64_t next_want_id{1};
        std::uint64_t active_operation{};
        std::uint64_t pending_retire_operation{};
        std::uint64_t next_operation{1};
        bool held_hardware{false};
        bool use_cleanup_pending{false};
        std::map<std::string, std::string> terms{};
        std::string reason{};
        std::string release_reason{};
        Clock::time_point deadline{Clock::time_point::max()};
        std::optional<PendingReplacement> pending_replacement{};
    };

    struct RegistrationHistory final {
        core::ConsumerId registration{};
        std::deque<RetiredGrant> entries{};
    };

    struct ScreenAttachmentState final {
        std::uint64_t next_attachment{1};
        std::uint64_t attached{};
        std::uint64_t active_attachment{};
        std::uint64_t active_grant{};
        OperationFence active_fence{};
        std::uint64_t retiring_attachment{};
        std::uint64_t retiring_grant{};
        bool visible{true};
        bool receiver_retired{false};
        bool infotainment_retired{false};
        std::optional<OperationFence> retiring_fence{};
    };

    Slot& slot(ResourceKind kind) noexcept { return slots_[static_cast<std::size_t>(kind)]; }
    const Slot& slot(ResourceKind kind) const noexcept { return slots_[static_cast<std::size_t>(kind)]; }

    void begin_screen_use_retire(Clock::time_point now);
    void maybe_complete_screen_retirement(Clock::time_point now);

    void emit(core::ConsumerId registration, ResourceKind kind, std::uint64_t number,
              ResourceState state, std::string_view reason);
    void record_retired(core::ConsumerId registration, ResourceKind kind, std::uint64_t grant,
                        ResourceState final_state, std::string_view reason);
    [[nodiscard]] const RetiredGrant* find_retired(ResourceKind kind, std::uint64_t grant) const noexcept;
    [[nodiscard]] std::optional<core::ConsumerId> find_grant_owner(ResourceKind kind,
                                                                   std::uint64_t grant) const noexcept;
    void cancel_pending_replacement(Slot& s, std::string_view reason);
    void start_revoke(Slot& s, Clock::time_point deadline, std::string_view revocation_reason,
                      std::string_view release_reason, Clock::time_point now);
    void complete_release(Slot& s, std::string_view reason);
    void mark_unproven(Slot& s, std::string_view reason);
    [[nodiscard]] std::map<std::string, std::string> format_barrier_summary(
        core::ConsumerId registration, Clock::time_point now, bool transport_active) const;
    [[nodiscard]] std::map<std::string, std::string> format_revoke_reply(
        const Slot& s, core::ConsumerId registration, std::uint64_t grant,
        Clock::time_point now) const;
    [[nodiscard]] static std::uint64_t deadline_ms_left(Clock::time_point deadline,
                                                        Clock::time_point now) noexcept;
    [[nodiscard]] static Clock::time_point add_ms(Clock::time_point base,
                                                  std::uint32_t ms) noexcept;

    std::uint64_t incarnation_{};
    ResourceProofHooks* hooks_{nullptr};
    EmitFn on_change_{};
    std::uint64_t barrier_generation_{1};
    bool barrier_raised_{true};
    Clock::time_point barrier_deadline_{Clock::time_point::max()};
    std::array<Slot, 4> slots_{};
    std::deque<RegistrationHistory> history_{};
    ScreenAttachmentState screen_{};
};

} // namespace aa::ipc
