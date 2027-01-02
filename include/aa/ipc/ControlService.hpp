// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/config/ContentMargins.hpp>

#include <aa/core/Ids.hpp>
#include <aa/helper/Confirmation.hpp>
#include <aa/core/Result.hpp>
#include <aa/ipc/AudioControl.hpp>
#include <aa/ipc/Control.hpp>
#include <aa/ipc/LocationSource.hpp>
#include <aa/ipc/PairingGate.hpp>
#include <aa/ipc/PeerCredentials.hpp>
#include <aa/ipc/ResourceGrants.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace aa::ipc {

// Contract projection state (GetState / StateChanged). This is the control
// surface's own state; the ten-state session machine (aa/session) is driven by
// the session owner and is not duplicated here.
enum class ProjectionState { stopped, projecting };

[[nodiscard]] constexpr std::string_view to_string(ProjectionState state) noexcept {
    switch (state) {
    case ProjectionState::stopped: return "stopped";
    case ProjectionState::projecting: return "projecting";
    }
    return "unknown";
}

struct StateSnapshot final {
    ProjectionState projection{ProjectionState::stopped};
    core::ConsumerId consumer{};

    [[nodiscard]] friend bool operator==(const StateSnapshot&, const StateSnapshot&) noexcept =
        default;
};

enum class DiagnosticSeverity { info, warning, error };

[[nodiscard]] constexpr std::string_view to_string(DiagnosticSeverity severity) noexcept {
    switch (severity) {
    case DiagnosticSeverity::info: return "info";
    case DiagnosticSeverity::warning: return "warning";
    case DiagnosticSeverity::error: return "error";
    }
    return "unknown";
}

// Typed control-surface occurrences, one per D-Bus signal in the contract.
// The wire adapter maps these to PairingRequest/PairingOpened/PairingClosed/
// StateChanged/DiagnosticEvent; nothing here carries audio, video or any other
// high-rate payload.
struct StateChanged final {
    ProjectionState projection{};
    core::ConsumerId consumer{};
};
struct PairingRequested final {
    core::PairingRequestId request{};
};
struct PairingOpened final {
    core::PairingRequestId request{};
};
struct PairingClosed final {
    core::PairingRequestId request{};
};
struct PairingCompleted final {
    core::PairingRequestId request{};
    std::string outcome{};
};
struct DiagnosticEmitted final {
    DiagnosticSeverity severity{};
    std::string_view event{};  // stable literal name, never dynamic data
    std::uint64_t subject{};
};

struct PhonesChanged final {};

using ControlEvent =
    std::variant<StateChanged, PairingRequested, PairingOpened, PairingClosed, PairingCompleted,
                 DiagnosticEmitted, ResourceChangedEvent, PhonesChanged, AudioFocusRequested,
                 AudioStateChanged>;

class ControlEventSink {
public:
    virtual ~ControlEventSink() = default;
    ControlEventSink() = default;
    ControlEventSink(const ControlEventSink&) = delete;
    ControlEventSink& operator=(const ControlEventSink&) = delete;
    ControlEventSink(ControlEventSink&&) = delete;
    ControlEventSink& operator=(ControlEventSink&&) = delete;

    virtual void emit(const ControlEvent& event) = 0;
};

// ForgetPhone seam: the trust-store binding (phone id -> identity erase) is
// todo 27 and plugs in here; the control surface owns only the authorization
// gate and typed id validation around it.
// Trust-store seam (task 21 forget path, task 27 approval flow). The control
// surface owns only the authorization gate, the one-time request-id gate and
// typed id validation; every trust-store mutation is forwarded here so the
// store changes ONLY after ConfirmPhonePairing for the SAME one-time request
// id. Typed minimal extension over the task-21 forget-only seam (task 27):
//   - pairing_requested  : a request id was issued; bind the presented phone
//     identity and start the pairing window. Rejects (and nothing is written)
//     when no phone identity is presenting itself.
//   - pairing_confirmed  : the same request id was confirmed within the
//     window; approve-once and persist. Late confirms are rejected and NOT
//     persisted.
//   - pairing_cancelled  : request/window closed without any store change.
//   - reap_expired       : return (and drop) request ids whose pairing window
//     just expired WITHOUT persisting anything. The caller must release the
//     gate entries for the returned ids and emit exactly one PairingClosed
//     each; expired ids are propagated here so the one-time gate can never
//     keep a dead pairing request consuming admission capacity.
//   - take_invalidated_pairings : drain the request ids whose pending pairing
//     was invalidated by a successful (or committed-but-not-durable) forget.
//     The caller must release each id's gate entry and emit exactly one
//     PairingClosed BEFORE returning the forget result; the drain clears the
//     buffer. A pre-replacement forget failure invalidates nothing.
// How withdrawing a stored approval ended.
enum class StoreRetraction { failed, not_durable, durable };

// How long a receiver that has to stop waits for an approval that is still
// being written (#90). Longer than the stalls seen (about 30 s), shorter than
// systemd's default stop timeout (90 s).
inline constexpr std::chrono::seconds kApprovalStopWait{45};

class PhoneDirectory {
public:
    virtual ~PhoneDirectory() = default;
    PhoneDirectory() = default;
    PhoneDirectory(const PhoneDirectory&) = delete;
    PhoneDirectory& operator=(const PhoneDirectory&) = delete;
    PhoneDirectory(PhoneDirectory&&) = delete;
    PhoneDirectory& operator=(PhoneDirectory&&) = delete;

    [[nodiscard]] virtual core::Result<void> forget(core::PhoneId phone) = 0;
    [[nodiscard]] virtual core::Result<std::vector<std::map<std::string, std::string>>> list_phones() const {
        return std::vector<std::map<std::string, std::string>>{};
    }
    virtual std::optional<helper::RevocationV1> take_revocation_v1() { return std::nullopt; }
    [[nodiscard]] virtual core::Result<void> pairing_requested(
        core::PairingRequestId request) = 0;
    [[nodiscard]] virtual core::Result<core::PhoneId> pairing_confirmed(
        core::PairingRequestId request) = 0;
    // The result of a pairing_confirmed() that answered trust_approval_pending,
    // or trust_approval_pending while its write is still running (#90).
    [[nodiscard]] virtual core::Result<core::PhoneId> poll_approval() { return Error{ErrorCode::trust_rejected}; }
    // Set when the last approval was written, was not durable, and was
    // withdrawn again. Bluetooth approvals only: they are never left stored or
    // offered to the helper unless durable, whoever is connected by then.
    [[nodiscard]] virtual std::optional<StoreRetraction> approval_withdrawn() const { return std::nullopt; }
    // Stop waiting for the write that is still running. Its result stays unknown.
    virtual void abandon_approval() {}
    // Validate the bound request and expire it without persisting. Called
    // before privileged confirmation; pairing_confirmed rechecks after RPC.
    virtual core::Result<void> validate_pairing(core::PairingRequestId) {
        return Error{ErrorCode::trust_unknown_phone};
    }
    // Populated only by the last committed-but-not-durable confirmation.
    virtual std::optional<core::PhoneId> committed_pairing() const { return std::nullopt; }
    virtual void pairing_cancelled(core::PairingRequestId request) = 0;
    [[nodiscard]] virtual std::vector<core::PairingRequestId> reap_expired() = 0;
    [[nodiscard]] virtual std::vector<core::PairingRequestId> take_invalidated_pairings() = 0;
    virtual core::Result<void> note_wireless_candidate(const helper::PeerIdentity&) {
        return Error{ErrorCode::trust_unknown_phone};
    }
    virtual bool same_wireless_identity(const helper::PeerIdentity& a,
                                        const helper::PeerIdentity& b) const { return a == b; }
    virtual std::optional<helper::PeerIdentity> wireless_identity(core::PhoneId) const { return std::nullopt; }
    virtual core::Result<core::PhoneId> lookup_wireless(const helper::PeerIdentity&) const {
        return core::PhoneId{0};
    }
    struct PendingAdoption final {
        core::PhoneId phone{};
        helper::PeerIdentity peer{};
        std::uint64_t marker{};
    };
    virtual core::Result<core::PhoneId> adopt_wireless(const helper::PeerIdentity&, std::uint64_t) {
        return Error{ErrorCode::trust_rejected};
    }
    virtual core::Result<void> finalize_adopted(core::PhoneId, std::uint64_t) { return {}; }
    virtual std::vector<PendingAdoption> pending_adoptions() const { return {}; }
    virtual core::Result<void> retract_adopted(core::PhoneId phone) { return forget(phone); }
    // Every approved wireless identity (the bond authority sent to the helper's reconciliation);
    // nullopt when the store is unusable, so nothing is reconciled and the helper stays fail-closed.
    virtual std::optional<std::vector<helper::PeerIdentity>> approved_wireless() const { return std::nullopt; }
    virtual std::optional<helper::PeerIdentity> pairing_wireless_identity(core::PairingRequestId) const { return std::nullopt; }
    virtual std::optional<helper::PeerIdentity> take_expired_wireless_identity(core::PairingRequestId) {
        return std::nullopt;
    }
    // GetPairingCandidate (#133): the redacted description of the phone a
    // pending request is bound to, for the explicit human yes/no. A directory
    // that requires the candidate to be presented before ConfirmPhonePairing
    // (the wired enrolment) records the presentation here. nullopt: nothing to
    // present (unknown/expired request).
    virtual std::optional<std::map<std::string, std::string>> pairing_candidate(core::PairingRequestId) {
        return std::nullopt;
    }
    // True only for a directory whose requests carry a wired candidate (the
    // wired enrolment). Otherwise GetPairingCandidate is refused with
    // trust_not_wired_candidate BEFORE any liveness check, and the live request
    // (with any helper binding a wireless prepare() made) stays untouched: it
    // is still confirmed or cancelled through the usual retirement paths.
    virtual bool presents_candidates() const { return false; }
};

// The active session user the caller's Unix UID must equal. Production fills
// this from the receiver's own session user; tests set it explicitly.
struct ControlServiceConfig final {
    std::uint32_t session_unix_uid{};
    bool screen_gate{};
    // Row 3 grant core (docs/resource-handoff.md §2, §3.3). Defaults to
    // standalone; managed mode requires explicit opt-in (test flag / row 2).
    ResourceModePolicy resource_mode{};
    // Optional fixed incarnation for deterministic host tests (0 = random).
    std::uint64_t resource_incarnation{0};
};

enum class ProjectionTransport { wired, wireless };

// A new request fences even an earlier run of the same phone.
struct SessionSelection final {
    ProjectionTransport transport{};
    core::PhoneId phone{};
    std::uint64_t generation{};
    friend bool operator==(const SessionSelection&, const SessionSelection&) = default;
};

class VideoSettings;
class DisplaySettings;
class DayNightSettings;
class RuntimeSettings;
class LiveApply;

struct ProjectionPolicy final {
    bool ready{};
    bool wired{true};
    bool wireless{true};
    // Validate provisioning and open media listeners. Standalone does this
    // on entering projection-ready, managed once per selection in the supervisor.
    std::function<core::Result<void>()> check_ready{};
    // Invoked on StartProjection before acknowledging the request, so the
    // supervisor can invalidate stale queued connections at the request
    // boundary while keeping the projection-ready listener open. A non-OK
    // result aborts StartProjection before entering projecting.
    std::function<core::Result<void>()> before_start_projection{};
    std::optional<ProjectionTransport> active_transport{};
    VideoSettings* video{};
    DisplaySettings* display{};
    // ApplySettingsNow / GetApplyStatus (1.10.0, settings.apply_now).
    LiveApply* apply{};
    // GetRuntimeSettings / SetRuntimeSetting / ResetRuntimeSetting (1.11.0,
    // settings.runtime).
    RuntimeSettings* runtime{};
    // Return only once the managed worker has cleared its copy or exited.
    std::function<void(bool withdraw)> clear_worker_location{};
};

struct ControlServiceDeps final {
    PeerCredentialLookup& credentials;
    ControlEventSink& events;
    PairingIdSource& pairing_ids;
    PhoneDirectory& phones;
    helper::Confirmation* confirmation{nullptr};
    std::function<std::chrono::steady_clock::time_point()> clock{};
    std::function<bool()> session_active{};
    ProjectionPolicy* projection_policy{};
    // Standalone wired can project before a consumer registers. Called on
    // StopProjection, and when unregister or owner loss ends a started projection.
    std::function<bool()> stop_legacy_projection{};
    config::ContentMargins* content_margins{};
    bool wired_margins_next_session{};
    // SetDayNight / GetDayNight (1.9.0, display.day_night). Owned by the
    // receiver; the session applies it through the night-mode sensor.
    DayNightSettings* day_night{};
    // Row 3 proof hooks for managed resource grants (optional).
    ResourceProofHooks* resource_proof_hooks{nullptr};
    // The audio handoff (docs/audio-handoff.md). Only a program that carries
    // it passes one. Without it the audio members refuse and an `audio` grant
    // stays a plain grant.
    AudioControl* audio{nullptr};
};

// Session D-Bus control dispatcher (task 21) for
// org.custom.AndroidAutoReceiver1: contract methods with their
// authorization semantics, the one-time pairing request-id gate, and the
// typed event stream behind the contract's signals.
//
// Ownership/threading: one instance per receiver, driven from the session
// thread (the future D-Bus adapter parses wire arguments at the boundary and
// posts here). Every method takes the caller's D-Bus connection name exactly
// as the bus delivered it; authorization always fails closed.
//
// Admission (single active session consumer): only the registered consumer —
// caller Unix UID equal to the active session user AND caller owning the
// registered consumer name — may drive projection control or pairing. Read
// status (state, capabilities, ping) stays open to every caller.
class ControlService final {
public:
    static constexpr std::size_t kSourceRetirementAttemptBudget = 4;
    static constexpr std::chrono::milliseconds kSourceRetirementTimeBudget{500};

    ControlService(ControlServiceConfig config, ControlServiceDeps deps)
        : config_(std::move(config)), credentials_(deps.credentials), events_(deps.events),
          phones_(deps.phones), gate_(deps.pairing_ids), confirmation_(deps.confirmation),
          clock_(std::move(deps.clock)), session_active_(std::move(deps.session_active)),
          projection_policy_(deps.projection_policy),
          stop_legacy_projection_(std::move(deps.stop_legacy_projection)),
          content_margins_(deps.content_margins), wired_margins_next_session_(deps.wired_margins_next_session),
          day_night_(deps.day_night), audio_(deps.audio),
          proof_hooks_(deps.resource_proof_hooks, deps.audio) {
        if (config_.resource_mode.mode == ResourceMode::managed) {
            grants_.emplace(config_.resource_incarnation, proof_hooks_.any() ? &proof_hooks_ : nullptr,
                            [this](const ResourceChangedEvent& event) { resource_changed(event); });
            // Managed mode always starts with the local screen gate closed (§4.4).
            screen_generation_.store(1);
            if (audio_) bind_audio();
        } else {
            audio_ = nullptr;
        }
    }

    // RegisterConsumer / UnregisterConsumer.
    [[nodiscard]] core::Result<core::ConsumerId> register_consumer(const BusName& caller,
                                                                   const BusName& consumer_name);
    [[nodiscard]] core::Result<void> unregister_consumer(const BusName& caller);

    // Lookup-on-use owner reconciliation (the minimal POSIX bus client has no
    // event loop, so there is no NameOwnerChanged monitoring): if a consumer is
    // registered, re-resolve its owned name through the credential lookup and
    // compare against the stored UNIQUE connection. Absent, different or
    // unverifiable ownership all revoke authority and tear the registration
    // down (lookup failures close conservatively, so unverifiable == revoked). With no registration this is a no-op. The future runtime
    // (task 24) MUST call this while idle: lookup-on-use cannot detect an idle
    // disconnect on its own.
    void refresh_consumer_owner() { refresh_consumer_owner({}); }
    void shutdown() {
        if (registered_) teardown("consumer_unregistered", DiagnosticSeverity::info);
    }
    // Emit a structured receiver diagnostic event onto the control bus.
    void emit_diagnostic(DiagnosticSeverity severity, std::string_view event,
                         std::uint64_t subject = 0) {
        events_.emit(DiagnosticEmitted{severity, event, subject});
    }
    [[nodiscard]] core::ConsumerId registered_consumer() const noexcept {
        return registered_.has_value() ? registered_->consumer : core::ConsumerId{};
    }

    [[nodiscard]] core::Result<void> start_session(const BusName& caller, std::uint64_t incarnation,
                                                   std::string_view transport, core::PhoneId phone);
    [[nodiscard]] core::Result<std::vector<std::map<std::string, std::string>>> list_attached_phones(
        const BusName& caller);
    // Receiver loop only. Observations never grant permission to start.
    void observe_phones(ProjectionTransport transport, std::vector<core::PhoneId> phones);
    [[nodiscard]] std::optional<SessionSelection> selected_session() const { return selection_; }
    void end_session(SessionSelection completed);

    // StartProjection / StopProjection / RequestIdrRecovery.
    [[nodiscard]] core::Result<void> start_projection(const BusName& caller);
    [[nodiscard]] core::Result<void> stop_projection(const BusName& caller);
    [[nodiscard]] core::Result<void> set_screen_visible(const BusName& caller, bool visible);
    // Zero retains legacy behaviour. Odd generations are hidden. Even after
    // a rapid hide/show the session must retire the previous picture.
    [[nodiscard]] std::uint64_t screen_generation() const noexcept { return screen_generation_.load(); }
    [[nodiscard]] core::Result<void> request_idr_recovery(const BusName& caller);
    [[nodiscard]] core::Result<void> set_projection_mode(const BusName& caller, std::string_view mode);
    [[nodiscard]] core::Result<void> set_video_choice(const BusName& caller, bool path, std::string_view value);
    [[nodiscard]] core::Result<std::map<std::string, std::string>> video_settings(const BusName& caller);
    [[nodiscard]] core::Result<std::vector<std::map<std::string, std::string>>> video_options(const BusName& caller);
    [[nodiscard]] core::Result<void> report_video_path(const BusName& caller, std::uint64_t projection,
        std::string_view effective, std::string_view cause, bool operator_override);
    [[nodiscard]] core::Result<void> report_video_support(const BusName& caller, std::string_view path,
                                                          std::string_view cause);
    [[nodiscard]] core::Result<void> set_transport_enabled(const BusName& caller,
                                                           std::string_view transport, bool enabled);
    [[nodiscard]] core::Result<std::string> set_content_margins(const BusName&, config::ContentMargins::Geometry);
    [[nodiscard]] core::Result<std::map<std::string, std::string>> content_margins_status(const BusName&);
    [[nodiscard]] config::ContentMargins* content_margins() const { return content_margins_; }
    // GetDisplayDescription / SetDisplayDescription (1.8.0, display.description).
    [[nodiscard]] core::Result<std::map<std::string, std::string>> display_description(const BusName&);
    [[nodiscard]] core::Result<void> set_display_description(const BusName&,
                                                             const std::map<std::string, std::string>&);
    // SetDayNight / GetDayNight (1.9.0, display.day_night): the night-mode
    // sensor value, sent live to a running session and at every session start.
    [[nodiscard]] core::Result<void> set_day_night(const BusName&, std::string_view mode);
    [[nodiscard]] core::Result<std::map<std::string, std::string>> day_night_status(const BusName&);
    [[nodiscard]] DayNightSettings* day_night() const noexcept { return day_night_; }
    [[nodiscard]] core::Result<void> set_navigation_focus(const BusName&, std::string_view holder);
    [[nodiscard]] core::Result<std::map<std::string, std::string>> navigation_focus_status(const BusName&);
    [[nodiscard]] bool phone_navigation_focus() const noexcept { return phone_navigation_focus_.load(); }
    void report_navigation_request(std::optional<bool> requested) noexcept;

    // 1.15.0 (#269): resource grant core (rules G1-G8). Standalone receivers
    // refuse all grant methods with session_illegal_transition.
    [[nodiscard]] core::Result<std::map<std::string, std::string>> get_resources(const BusName& caller);
    [[nodiscard]] core::Result<std::uint64_t> grant_resource(
        const BusName& caller, std::uint64_t incarnation, std::string_view resource,
        std::uint64_t want_id, std::uint64_t replaces,
        const std::map<std::string, std::string>& terms);
    [[nodiscard]] core::Result<void> refuse_resource(
        const BusName& caller, std::uint64_t incarnation, std::string_view resource,
        std::uint64_t want_id, std::string_view reason);
    [[nodiscard]] core::Result<std::map<std::string, std::string>> revoke_resource(
        const BusName& caller, std::uint64_t incarnation, std::string_view resource,
        std::uint64_t number, std::uint32_t deadline_ms, std::string_view reason);
    [[nodiscard]] core::Result<std::map<std::string, std::string>> get_grant(
        const BusName& caller, std::uint64_t incarnation, std::string_view resource,
        std::uint64_t number);
    [[nodiscard]] core::Result<std::map<std::string, std::string>> release_all(
        const BusName& caller, std::uint64_t incarnation, std::uint32_t deadline_ms,
        std::string_view reason);
    [[nodiscard]] core::Result<void> resume_grants(
        const BusName& caller, std::uint64_t incarnation, std::uint64_t barrier);
    // 1.18.0 (#269, §4.4): confirm decoder/GPU retirement for an ended or
    // revoked screen attachment generation. Standalone refuses with IllegalTransition.
    [[nodiscard]] core::Result<void> confirm_screen_retired(
        const BusName& caller, std::uint64_t incarnation, std::uint64_t number,
        std::uint64_t attachment);
    // Receiver-side managed screen attachment and gate lifecycle (§4.4).
    // 1.32.0 (#235): the audio handoff, docs/audio-handoff.md §2.1.
    [[nodiscard]] core::Result<AudioEndpoint> open_audio(
        const BusName& caller, std::uint64_t incarnation, std::uint64_t grant,
        std::uint64_t session, std::uint32_t version, std::uint32_t max_payload);
    [[nodiscard]] core::Result<void> confirm_audio_retired(
        const BusName& caller, std::uint64_t incarnation, std::uint64_t grant,
        std::uint64_t session, std::string_view proof);
    [[nodiscard]] core::Result<void> reply_audio_focus(
        const BusName& caller, std::uint64_t incarnation, std::uint64_t registration,
        std::uint64_t session, std::uint64_t grant, std::uint64_t request, std::uint32_t state);
    [[nodiscard]] core::Result<void> set_audio_focus(
        const BusName& caller, std::uint64_t incarnation, std::uint64_t grant,
        std::uint64_t session, std::uint32_t state);
    [[nodiscard]] std::uint64_t on_screen_attached(std::uint64_t attachment = 0);
    void on_screen_detached(std::uint64_t attachment);
    [[nodiscard]] bool try_activate_screen();
    void on_screen_session_ended();
    // Fenced receiver gate-close proof: only a proof matching the current odd
    // screen_generation is accepted. Retained while the gate stays closed at
    // that generation so a subsequent detach/revoke while hidden still has
    // receiver proof; invalidated whenever the gate reopens.
    void report_screen_receiver_retired(std::uint64_t closed_generation);
    void report_screen_receiver_retired();
    [[nodiscard]] bool screen_gate_open() const noexcept;
    // Managed mode: random non-zero token of the current open period, which the
    // first record on every input.sock connection must carry (#441). 0 while the
    // gate is closed, in standalone mode, or if the OS CSPRNG failed (input then
    // stays refused until the next open). Never log it.
    [[nodiscard]] std::uint64_t screen_open_token() const noexcept;
    void set_screen_token_source_for_test(std::function<std::uint64_t()> source) {
        screen_token_source_for_test_ = std::move(source);
    }
    [[nodiscard]] std::uint64_t screen_retiring_attachment() const noexcept;
    [[nodiscard]] ResourceGrantCore* resource_grants() noexcept {
        return grants_.has_value() ? &*grants_ : nullptr;
    }
    [[nodiscard]] const ResourceGrantCore* resource_grants() const noexcept {
        return grants_.has_value() ? &*grants_ : nullptr;
    }

    // 1.13.0 (sensor.location). Empty map clears the fix. Never log these fields.
    [[nodiscard]] core::Result<void> set_location_provider(const BusName&, bool enabled);
    [[nodiscard]] core::Result<void> push_location(const BusName&, std::map<std::string, std::string> fields);
    [[nodiscard]] LocationSource& location() noexcept { return location_; }
    [[nodiscard]] bool consume_idr_recovery_request() noexcept {
        return idr_recovery_requested_.exchange(false);
    }
    // ApplySettingsNow (1.10.0): applies the saved settings to the running
    // projection. Returns next_session, nothing_to_apply or applying.
    [[nodiscard]] core::Result<std::string> apply_settings_now(const BusName&);
    [[nodiscard]] core::Result<std::map<std::string, std::string>> apply_status(const BusName&);
    // GetRuntimeSettings / SetRuntimeSetting / ResetRuntimeSetting (1.11.0,
    // settings.runtime): typed, bounded operator settings on the packaged
    // supervisor; live ones reach the running session at once.
    [[nodiscard]] core::Result<std::vector<std::map<std::string, std::string>>> runtime_settings(const BusName&);
    [[nodiscard]] core::Result<void> set_runtime_setting(const BusName&, std::string_view name,
                                                         std::string_view value);
    [[nodiscard]] core::Result<void> reset_runtime_setting(const BusName&, std::string_view name);
    [[nodiscard]] RuntimeSettings* runtime_settings_policy() const {
        return projection_policy_ ? projection_policy_->runtime : nullptr;
    }
    [[nodiscard]] LiveApply* live_apply() const {
        return projection_policy_ ? projection_policy_->apply : nullptr;
    }
    // A RequestIdrRecovery that arrived while a live path switch waits for
    // its keyframe: the transport forces a focus transition (the A26 ignores
    // a plain IDR request). Consumed instead of the plain request.
    [[nodiscard]] bool consume_forced_keyframe_request() noexcept {
        return forced_keyframe_requested_.exchange(false);
    }

    // Pairing flow: one-time request ids, window opens only on confirm.
    [[nodiscard]] core::Result<core::PairingRequestId> request_add_phone(const BusName& caller);
    [[nodiscard]] core::Result<void> confirm_phone_pairing(const BusName& caller,
                                                           core::PairingRequestId request);
    [[nodiscard]] core::Result<void> cancel_phone_pairing(const BusName& caller,
                                                          core::PairingRequestId request);
    [[nodiscard]] core::Result<void> forget_phone(const BusName& caller, core::PhoneId phone);
    // Managed Bluetooth (1.20.0, docs/resource-handoff.md §4.2): adopt an
    // infotainment-paired bond and look up an already-approved phone by exact
    // (address, adapter) without exposing raw addresses in signals or logs.
    [[nodiscard]] core::Result<core::PhoneId> adopt_bonded_phone(const BusName& caller,
                                                                 std::string_view address,
                                                                 std::string_view adapter);
    [[nodiscard]] core::Result<core::PhoneId> lookup_phone(const BusName& caller,
                                                           std::string_view address,
                                                           std::string_view adapter);
    [[nodiscard]] core::Result<std::vector<std::map<std::string, std::string>>> list_phones(
        const BusName& caller);
    [[nodiscard]] core::Result<std::string> pairing_outcome(const BusName& caller,
                                                            core::PairingRequestId request);
    core::Result<std::map<std::string, std::string>> pairing_comparison(const BusName&, core::PairingRequestId);
    // GetPairingCandidate: consumer-only, for a request this consumer holds
    // pending (not yet confirmed). Never broadcast; the reply is redacted.
    core::Result<std::map<std::string, std::string>> pairing_candidate(const BusName&, core::PairingRequestId);
    core::Result<void> respond_pairing_comparison(const BusName&, core::PairingRequestId, helper::ComparisonResponse);

    // Managed wired approval (#455), receiver side only (never a bus method).
    // The supervisor's enrolment probe refused a never-approved USB phone and
    // the directory holds it as the candidate (WiredEnrolment::note_refused).
    // Opens a one-time pairing request on behalf of the registered consumer
    // and emits PairingRequest, so the consumer can ask its owner before any
    // projection. The consumer answers through the usual GetPairingCandidate,
    // ConfirmPhonePairing (yes) and CancelPhonePairing (no). These requests
    // never involve the Bluetooth helper. Refused (illegal transition) in
    // standalone mode, without a registered consumer, or for a directory that
    // presents no wired candidates.
    [[nodiscard]] core::Result<core::PairingRequestId> open_wired_prompt();
    // The phone went away: close a still-pending prompt (PairingClosed,
    // outcome "cancelled"). No-op for an answered or unknown request.
    void close_wired_prompt(core::PairingRequestId request);
    // The recorded outcome ("pending", "approved", "not_durable", ...) of a
    // request, nullopt once it has aged out of the outcome table.
    [[nodiscard]] std::optional<std::string> recorded_pairing_outcome(core::PairingRequestId request) const;
    // An enrolment probe (#455) or a stopped USB worker that has not exited yet
    // (#520) holds a USB device. It counts as transport still unwinding in
    // GetResources and ReleaseAll, so a release is never reported complete
    // while it lives. The supervisor clears it only after the reap.
    void set_usb_worker_active(bool active) noexcept { usb_worker_active_ = active; }

    // GetState / GetCapabilities / Ping (open to every caller). state()
    // reconciles the incumbent owner before snapshotting and can emit the
    // teardown events, so it is not const or noexcept.
    [[nodiscard]] StateSnapshot state();
    // capabilities() is the complete map (GetExtendedCapabilities, 1.8.0).
    // GetCapabilities replies with legacy_capabilities(): only the keys that
    // existed in 1.6.0, at most 16 entries, because 1.4-1.6 clients refuse a
    // longer reply. Keys added from 1.8.0 on appear only in the full map.
    [[nodiscard]] std::map<std::string, std::string> capabilities() const;
    [[nodiscard]] std::map<std::string, std::string> legacy_capabilities() const;
    [[nodiscard]] std::uint64_t ping() const noexcept;

    // SetDisplayViewport (consumer-only).
    [[nodiscard]] core::Result<void> set_display_viewport(const BusName& caller, Viewport viewport);
    // Cached projection viewport: the value set by the consumer-owned
    // SetDisplayViewport call; cleared when the consumer registration ends.
    [[nodiscard]] VideoSettings* video_policy() const {
        return projection_policy_ ? projection_policy_->video : nullptr;
    }
    [[nodiscard]] DisplaySettings* display_policy() const {
        return projection_policy_ ? projection_policy_->display : nullptr;
    }
    [[nodiscard]] std::optional<Viewport> viewport() const { return viewport_; }

    // An accepted approval is still being written to disk (#90).
    [[nodiscard]] bool approval_pending() const noexcept { return saving_.has_value(); }
    void abandon_approval() { phones_.abandon_approval(); }

    // Pairing-window observability (the todo-27 machinery hooks this). Cached:
    // reflects the gate state as of the last control call.
    [[nodiscard]] bool pairing_window_open() const noexcept { return gate_.window_open(); }
    std::size_t pending_revocations() const noexcept { return revocations_.size(); }
    std::optional<helper::RevocationProgress> revocation_progress(core::PhoneId phone) const;

private:
    void clear_location(bool withdraw);
    struct Registered final {
        core::ConsumerId consumer{};
        BusName name{};
        BusName connection{};
        std::uint32_t unix_uid{};
    };

    // Shared teardown for unregister and observed owner loss: projection goes
    // stopped (preserving that stopped event for the old consumer), every
    // pending/open pairing request closes exactly once, then registration and
    // the consumer-owned viewport clear behind a final cleared StateChanged and
    // the reason diagnostic ("consumer_unregistered" or "consumer_owner_lost").
    // The PairingGate instance and its issued-id history are PRESERVED: a
    // cycling id source can never reissue a spent id after teardown.
    void teardown(std::string_view reason, DiagnosticSeverity severity);

    void refresh_consumer_owner(core::PhoneId skip_phone);
    void report_failed_saves();
    [[nodiscard]] core::Result<Registered> require_consumer(core::PhoneId skip_phone = {});
    [[nodiscard]] core::Result<void> admit(const BusName& caller, const Registered& active);
    // An approval whose store write outlived the call (#90). refresh_consumer_owner()
    // finishes it once the write has ended.
    struct SavingApproval {
        Registered owner;
        core::PairingRequestId request;
        bool comparison;
        std::optional<helper::PeerIdentity> peer;
    };
    std::optional<SavingApproval> saving_;
    void poll_approval();
    void finish_comparison(core::PairingRequestId request);
    [[nodiscard]] core::Result<void> finish_approval(const SavingApproval& job, core::Result<core::PhoneId> approved);
    core::Result<void> persist_pairing(const Registered&, core::PairingRequestId);

    // Revokes an approved phone: store forget plus tracked external revocation (ForgetPhone's core).
    core::Result<void> revoke_phone(const Registered&, core::PhoneId,
                                    StoreRetraction* store_retraction = nullptr,
                                    core::PairingRequestId retracting_request = {});
    void record_pairing_pending(core::PairingRequestId request, core::ConsumerId consumer);
    void finalize_pairing_outcome(core::PairingRequestId request, std::string_view outcome);
    void close_enrolment(std::string_view reason, bool bond_recorded = false);
    // Bond reconciliation (docs/enrolment-ordering.md). Paced from refresh_consumer_owner(): due at
    // start, after any helper failure and whenever an enrolment ends without a commit; otherwise a
    // cheap owner/set check per second that reconciles a reappeared helper. A success resolves
    // every revocation record's bond leg whose identity the store no longer approves.
    void reconcile_bonds();
    bool recover_pending_adoptions();
    void request_reconcile() { reconcile_due_ = true; next_reconcile_ = std::chrono::steady_clock::time_point::min(); }
    bool reconcile_enrolment(core::PairingRequestId, bool bond_recorded);
    void advance_enrolment();
    struct PendingRevocation {
        helper::RevocationV1 snapshot;
        helper::RevocationProgress progress;
        bool not_durable;
        std::uint32_t failures{0};
        std::chrono::steady_clock::time_point next_attempt{
            std::chrono::steady_clock::time_point::min()};
        std::uint64_t ap_sequence{0};
    };
    struct CompletedRevocation {
        core::PhoneId phone{};
        bool not_durable{};
    };
    void record_completed_revocation(const PendingRevocation& record);
    [[nodiscard]] std::uint64_t latest_pending_ap_sequence() const noexcept;
    void settle_older_ap_revocations(std::uint64_t completed_sequence);
    [[nodiscard]] std::chrono::steady_clock::time_point now() const;
    // A numeric-comparison bond the helper may already manage whose enrolment did not complete:
    // the existing revocation record (bond leg + source retirement) removes it and blocks the
    // identity until acknowledged. It is retried by the same bounded loop as source-only records.
    void retire_acknowledged_pairing(core::ConsumerId, core::PairingRequestId,
                                     const std::optional<helper::PeerIdentity>&);
    core::Result<void> attempt_revocation(PendingRevocation& record, bool defer_ap = false);
    void retire_failed_pairing(core::ConsumerId, core::PairingRequestId,
                               const std::optional<helper::PeerIdentity>&);
    bool revocation_blocks(const helper::PeerIdentity&) const;

    ControlServiceConfig config_{};
    PeerCredentialLookup& credentials_;
    ControlEventSink& events_;
    PhoneDirectory& phones_;
    PairingGate gate_;
    helper::Confirmation* confirmation_{};
    std::function<std::chrono::steady_clock::time_point()> clock_{};
    std::function<bool()> session_active_{};
    ProjectionPolicy* projection_policy_{};
    std::function<bool()> stop_legacy_projection_{};
    config::ContentMargins* content_margins_;
    bool wired_margins_next_session_;
    LocationSource location_;
    DayNightSettings* day_night_{};
    AudioControl* audio_{};
    // AudioControl proves `audio`, the other backends keep what is theirs.
    class ProofHooks final : public ResourceProofHooks {
    public:
        ProofHooks(ResourceProofHooks* rest, AudioControl* audio) : rest_(rest), audio_(audio) {}
        [[nodiscard]] bool any() const { return rest_ || audio_; }
        [[nodiscard]] bool handles(ResourceKind kind) const override {
            return of(kind) && of(kind)->handles(kind);
        }
        [[nodiscard]] RetireOutcome begin_retire(const OperationFence& fence,
                                                 std::string_view reason) override {
            return of(fence.grant.resource)->begin_retire(fence, reason);
        }
        void retire_late_effect(const OperationFence& fence) override {
            of(fence.grant.resource)->retire_late_effect(fence);
        }

    private:
        [[nodiscard]] ResourceProofHooks* of(ResourceKind kind) const {
            return kind == ResourceKind::audio && audio_ ? audio_ : rest_;
        }
        ResourceProofHooks* rest_;
        AudioControl* audio_;
    } proof_hooks_;
    void bind_audio();
    // The registration that may use the audio members now.
    [[nodiscard]] core::Result<core::ConsumerId> audio_caller(const BusName& caller);
    void resource_changed(const ResourceChangedEvent& event);
    void sync_managed_screen_generation();
    std::optional<SessionSelection> selection_{};
    std::uint64_t selection_generation_{};
    std::map<ProjectionTransport, std::vector<core::PhoneId>> attached_{};
    std::optional<ResourceGrantCore> grants_{};
    std::uint64_t verified_paused_generation_{0};
    void publish_projection_stop(core::ConsumerId consumer);
    std::vector<PendingRevocation> revocations_;
    std::vector<CompletedRevocation> completed_revocations_;
    std::size_t source_retry_cursor_{0};
    std::uint64_t next_ap_sequence_{1};
    std::uint64_t next_adoption_request_{1};
    bool reconcile_due_{true};
    bool reconcile_failing_{};
    std::uint64_t reconcile_unadmitted_{};
    std::chrono::steady_clock::time_point next_reconcile_{std::chrono::steady_clock::time_point::min()};
    std::optional<Registered> registered_{};
    ProjectionState projection_{ProjectionState::stopped};
    std::optional<Viewport> viewport_{};
    std::atomic<bool> phone_navigation_focus_{true};
    // One snapshot across the standalone session and bus threads. Low two
    // bits encode none/request/release, upper bits count observations.
    std::atomic<std::uint64_t> navigation_request_{};
    std::atomic<std::uint64_t> screen_generation_{};
    std::uint64_t screen_open_token_{};
    std::function<std::uint64_t()> screen_token_source_for_test_{};
    std::atomic<bool> idr_recovery_requested_{false};
    std::atomic<bool> forced_keyframe_requested_{false};
    std::uint64_t next_consumer_id_{1};
    struct OpenPairing {
        core::PairingRequestId request;
        core::PhoneId phone;
        std::optional<helper::PeerIdentity> peer;
        std::chrono::steady_clock::time_point deadline;
        std::optional<std::uint64_t> presented_comparison{};
        bool awaiting_acceptance{};
        bool accepted{};
    };
    std::optional<OpenPairing> open_pairing_;
    struct PairingOutcomeRecord final {
        core::PairingRequestId request{};
        core::ConsumerId consumer{};
        std::string outcome{};
        bool terminal{false};
    };
    std::vector<PairingOutcomeRecord> pairing_outcomes_{};
    // Requests open_wired_prompt issued (bounded by PairingGate::kIssuedBudget).
    std::vector<core::PairingRequestId> wired_prompts_{};
    bool usb_worker_active_{false};
    [[nodiscard]] bool transport_active() const noexcept {
        return usb_worker_active_ || (projection_policy_ && projection_policy_->active_transport);
    }
    [[nodiscard]] bool is_wired_prompt(core::PairingRequestId request) const {
        return std::find(wired_prompts_.begin(), wired_prompts_.end(), request) != wired_prompts_.end();
    }
};

} // namespace aa::ipc
