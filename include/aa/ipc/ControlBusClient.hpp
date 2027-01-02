// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/core/Result.hpp>
#include <aa/core/Time.hpp>
#include <aa/ipc/ControlService.hpp>

#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace aa::ipc {

// Client side of the REAL todo-21 contract (org.custom.AndroidAutoReceiver1)
// for an authorized test consumer (task 24's dummy display). Every projection
// control operation is a contract method call on the session bus; nothing
// here bypasses the contract. Authorization is satisfied exactly as the
// contract requires: the connection owns its consumer name on the bus before
// RegisterConsumer, and the caller's Unix UID must equal the active session
// user (same-UID processes qualify; the receiver enforces it).
//
// Threading: caller-driven; one thread at a time per instance. Declared
// contract signals are parked during method exchanges and drained by
// wait_signal(), so interleaved signals are never lost. The local parked-signal
// queue is bounded (1024 entries); if fewer than 512 slots remain (the maximum
// one method exchange can park), method calls refuse before sending anything
// with ErrorCode::transport_queue_full (distinct from the receiver's own
// Error.QueueFull -> ErrorCode::ipc_queue_full) so no call executes on the
// receiver and no signal is dropped. Drain via wait_signal() and retry.
class ControlBusClient final {
public:
    // One declared contract signal as received on the wire (the six members
    // of the contract; per-member fields carry that member's arguments).
    struct ContractSignal final {
        std::string member{};
        ProjectionState projection{};
        core::ConsumerId consumer{};
        core::PairingRequestId request{};
        DiagnosticSeverity severity{};
        std::string event{};
        std::uint64_t subject{};
        std::string outcome{};
        // ResourceChanged (1.15.0, #269).
        std::uint64_t incarnation{};
        core::ConsumerId registration{};
        std::string resource{};
        std::uint64_t grant_number{};
        std::string resource_state{};
        std::string reason{};
        // AudioFocusRequested and AudioStateChanged (1.32.0, #235). The state
        // and cause of the latter are in resource_state and reason.
        std::uint64_t session{};
        std::uint64_t focus_request{};
        std::uint32_t focus_type{};
    };

    // subscribe: every contract signal. pairing_results: only PairingClosed and
    // PairingCompleted broadcast by the contract name's owner, so the daemon
    // never queues other broadcasts to this client. ignore: no subscription.
    // projection_and_pairing_results also subscribes to StateChanged.
    enum class Signals { subscribe, pairing_results, projection_and_pairing_results, ignore };

    // Connects to the session bus (DBUS_SESSION_BUS_ADDRESS). Clients that
    // only make method calls can skip the contract signal subscription.
    [[nodiscard]] static core::Result<ControlBusClient> connect(Signals signals = Signals::subscribe,
                                                                bool descriptors = false);

    ~ControlBusClient();
    ControlBusClient(const ControlBusClient&) = delete;
    ControlBusClient& operator=(const ControlBusClient&) = delete;
    ControlBusClient(ControlBusClient&& other) noexcept;
    ControlBusClient& operator=(ControlBusClient&& other) noexcept;

    // The receiver's daemon-stamped unique name; nullopt when no receiver
    // currently owns the contract name. Daemon and transport failures return
    // typed errors.
    [[nodiscard]] core::Result<std::optional<BusName>> receiver_owner();

    // Nonblocking check for a closed socket or a peer hangup, even with
    // unread replies. Unique names can be reused after a bus restart.
    [[nodiscard]] bool disconnected() const noexcept;

    [[nodiscard]] core::Result<core::ConsumerId> register_consumer(const BusName& consumer_name);
    [[nodiscard]] core::Result<void> unregister_consumer();
    [[nodiscard]] core::Result<void> start_projection();
    [[nodiscard]] core::Result<void> stop_projection();
    [[nodiscard]] core::Result<std::string> set_content_margins(config::ContentMargins::Geometry);
    [[nodiscard]] core::Result<std::map<std::string, std::string>> get_content_margins_status();
    // 1.8.0 display.description. A refused description is invalid_argument;
    // trust_store_not_durable means it was saved without a directory sync.
    [[nodiscard]] core::Result<std::map<std::string, std::string>> get_display_description();
    [[nodiscard]] core::Result<void> set_display_description(const std::map<std::string, std::string>&);
    // 1.9.0 (display.day_night). invalid_argument: the receiver refused the
    // mode. trust_store_not_durable: applied, directory sync failed.
    [[nodiscard]] core::Result<std::map<std::string, std::string>> get_day_night();
    [[nodiscard]] core::Result<void> set_day_night(std::string_view mode);
    [[nodiscard]] core::Result<void> set_navigation_focus(std::string_view holder);
    [[nodiscard]] core::Result<std::map<std::string, std::string>> get_navigation_focus();

    // 1.15.0 (#269): resource grant core (rules G1-G8).
    [[nodiscard]] core::Result<void> start_session(
        std::uint64_t incarnation, std::string_view transport, core::PhoneId phone);
    [[nodiscard]] core::Result<std::vector<std::map<std::string, std::string>>> list_attached_phones();
    [[nodiscard]] core::Result<std::map<std::string, std::string>> get_resources();
    [[nodiscard]] core::Result<std::uint64_t> grant_resource(
        std::uint64_t incarnation, std::string_view resource, std::uint64_t want_id,
        std::uint64_t replaces, const std::map<std::string, std::string>& terms);
    [[nodiscard]] core::Result<void> refuse_resource(
        std::uint64_t incarnation, std::string_view resource, std::uint64_t want_id,
        std::string_view reason);
    [[nodiscard]] core::Result<std::map<std::string, std::string>> revoke_resource(
        std::uint64_t incarnation, std::string_view resource, std::uint64_t number,
        std::uint32_t deadline_ms, std::string_view reason);
    [[nodiscard]] core::Result<std::map<std::string, std::string>> get_grant(
        std::uint64_t incarnation, std::string_view resource, std::uint64_t number);
    [[nodiscard]] core::Result<std::map<std::string, std::string>> release_all(
        std::uint64_t incarnation, std::uint32_t deadline_ms, std::string_view reason);
    [[nodiscard]] core::Result<void> resume_grants(
        std::uint64_t incarnation, std::uint64_t barrier);
    [[nodiscard]] core::Result<void> confirm_screen_retired(
        std::uint64_t incarnation, std::uint64_t number, std::uint64_t attachment);
    // 1.32.0 (#235): the audio handoff, docs/audio-handoff.md §2.1.
    // open_audio() needs a connection made with `descriptors`, and fails
    // channel_unsupported_capability at once without it.
    [[nodiscard]] core::Result<AudioEndpoint> open_audio(
        std::uint64_t incarnation, std::uint64_t grant, std::uint64_t session,
        std::uint32_t version, std::uint32_t max_payload);
    [[nodiscard]] core::Result<void> confirm_audio_retired(
        std::uint64_t incarnation, std::uint64_t grant, std::uint64_t session, std::string_view proof);
    [[nodiscard]] core::Result<void> reply_audio_focus(
        std::uint64_t incarnation, std::uint64_t registration, std::uint64_t session,
        std::uint64_t grant, std::uint64_t request, std::uint32_t state);
    [[nodiscard]] core::Result<void> set_audio_focus(
        std::uint64_t incarnation, std::uint64_t grant, std::uint64_t session, std::uint32_t state);
    [[nodiscard]] core::Result<core::PhoneId> adopt_bonded_phone(
        std::string_view address, std::string_view adapter);
    [[nodiscard]] core::Result<core::PhoneId> lookup_phone(
        std::string_view address, std::string_view adapter);
    [[nodiscard]] core::Result<void> request_bus_name(const BusName& name);

    // 1.13.0 (sensor.location). Empty map clears the fix. Never log these fields.
    [[nodiscard]] core::Result<void> set_location_provider(bool enabled);
    [[nodiscard]] core::Result<void> push_location(const std::map<std::string, std::string>& fields);
    // 1.10.0 settings.apply_now: next_session, nothing_to_apply or applying.
    [[nodiscard]] core::Result<std::string> apply_settings_now();
    [[nodiscard]] core::Result<std::map<std::string, std::string>> get_apply_status();
    // 1.11.0 settings.runtime. invalid_argument: unknown name or a value the
    // receiver refused. trust_store_not_durable: applied, directory sync failed.
    [[nodiscard]] core::Result<std::vector<std::map<std::string, std::string>>> get_runtime_settings();
    [[nodiscard]] core::Result<void> set_runtime_setting(std::string_view name, std::string_view value);
    [[nodiscard]] core::Result<void> reset_runtime_setting(std::string_view name);
    // Starts or collects one status call on the registered connection.
    // Empty means a reply is outstanding. Drive reads with wait_signal(0).
    [[nodiscard]] core::Result<std::optional<std::map<std::string, std::string>>> poll_content_margins_status();
    [[nodiscard]] core::Result<void> set_video_path(std::string_view path);
    [[nodiscard]] core::Result<void> set_video_profile(std::string_view profile);
    [[nodiscard]] core::Result<std::map<std::string, std::string>> get_video_settings();
    // Nonblocking forms, as poll_content_margins_status(): each starts or
    // collects one call. Empty means a reply is outstanding.
    [[nodiscard]] core::Result<std::optional<std::map<std::string, std::string>>> poll_video_settings();
    [[nodiscard]] core::Result<std::optional<std::vector<std::map<std::string, std::string>>>> poll_video_options();
    [[nodiscard]] core::Result<std::vector<std::map<std::string, std::string>>> list_video_options();
    [[nodiscard]] core::Result<void> report_video_path(std::uint64_t projection, std::string_view effective,
                                                       std::string_view cause, bool operator_override);
    // 1.25.0 (video.support): whether this display can run `path`
    // (gpu_zero_copy, or with 1.26.0 nvdec_cpu), before StartProjection. An empty cause means usable.
    [[nodiscard]] core::Result<void> report_video_support(std::string_view path, std::string_view cause);
    [[nodiscard]] core::Result<void> set_projection_mode(std::string_view mode);
    [[nodiscard]] core::Result<void> set_transport_enabled(std::string_view transport, bool enabled);
    [[nodiscard]] core::Result<void> set_screen_visible(bool visible);
    [[nodiscard]] core::Result<void> request_idr_recovery();
    [[nodiscard]] core::Result<void> set_display_viewport(Viewport viewport);
    [[nodiscard]] core::Result<StateSnapshot> get_state();
    // GetCapabilities: the frozen 1.6.0 key set, at most 16 entries.
    [[nodiscard]] core::Result<std::map<std::string, std::string>> get_capabilities();
    // GetExtendedCapabilities (1.8.0): every key, at most 64 entries. Callers
    // check contract.semver >= 1.8.0 first; older receivers return UnknownMethod.
    [[nodiscard]] core::Result<std::map<std::string, std::string>> get_extended_capabilities();
    [[nodiscard]] core::Result<std::uint64_t> ping();

    // Enrolment / approved-phone management (contract 1.1.0+ / 1.2.0+).
    [[nodiscard]] core::Result<std::vector<std::map<std::string, std::string>>> list_phones();
    [[nodiscard]] core::Result<std::string> pairing_outcome(core::PairingRequestId request);
    [[nodiscard]] core::Result<core::PairingRequestId> request_add_phone();
    [[nodiscard]] core::Result<std::map<std::string, std::string>> pairing_candidate(
        core::PairingRequestId request);
    [[nodiscard]] core::Result<void> confirm_phone_pairing(core::PairingRequestId request);
    [[nodiscard]] core::Result<void> cancel_phone_pairing(core::PairingRequestId request);
    [[nodiscard]] core::Result<void> forget_phone(core::PhoneId phone);

    // Waits for the next declared contract signal (parked ones first). An
    // expired wait is the typed error `timeout`; a negative timeout never
    // expires. A zero timeout never blocks and does bounded work: it reads
    // frames already on the socket, examining at most 16 per call, and keeps a
    // partial frame for the next call. Frames left over are read by later calls.
    [[nodiscard]] core::Result<ContractSignal> wait_signal(core::Milliseconds timeout);

    [[nodiscard]] const BusName& unique_name() const noexcept;

    struct Impl;

private:
    explicit ControlBusClient(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

} // namespace aa::ipc
