// SPDX-License-Identifier: GPL-3.0-or-later
#include <aa/config/InstallationMode.hpp>
#ifdef AA_MANAGED_QA
#include "../managed-qa/Admission.hpp"
#endif
#include "../day_night_event.hpp"
#include "../json_stdout.hpp"
#include "../RunRecord.hpp"
#include "../audio_relay.hpp"
#include "../managed_audio.hpp"
#include "../media_playout_options.hpp"
#include "../video_capabilities.hpp"
#include "../video_handoff.hpp"
#include "../video_profile_status.hpp"
#include "../wired_enrol_candidate.hpp"
#include "../screen_description.hpp"
//
// Wired end-to-end receiver entry point (task 30 phase-B harness driver): the
// composed receiver for the real approved phone over USB/AOA. It wires the
// task-28 USB/AOA link (open_wired_link: admit_via(TrustStore)) into the
// task-30 integrator (aa::app::WiredSession) and serves the task-22 video
// socket, the task-24 input socket, the task-25 audio router and the task-21
// D-Bus control contract that the dummy display (tools/dummy-display)
// registers against. It implements no module internals.
//
// TEST/QA TOOLING: this drives the live qualification round (tools/wired-qa);
// the production service packaging is todo 41. Pairing is deliberately NOT
// opened here: the approved-phones store must be pre-loaded (fail closed, task
// 27 semantics); only ForgetPhone mutates it (mid-session revoke).
//
// Threading: one SESSION thread runs every transport interaction (the
// Transport contract: the session thread is the only caller of
// open/send/receive/close). Display input events are queued by the input
// thread and drained by the session thread between receives (input is
// low-rate; during projection a media frame bounds the drain latency). The
// main thread owns the D-Bus dispatch loop, video-consumer accept and the run
// budget. The session thread is the only caller of WiredSession methods.

#include <aa/app/AvAudioRegistration.hpp>
#include <aa/app/WiredEnrolment.hpp>
#include <aa/app/WiredLink.hpp>
#include <aa/app/WiredPhoneControl.hpp>
#include <aa/app/WiredSession.hpp>
#include <aa/audio/AudioRenderWorker.hpp>
#include <aa/audio/AudioRouter.hpp>
#include <aa/audio/AudioTelemetry.hpp>
#include <aa/audio/AvCreditJson.hpp>
#include <aa/channels/SensorSink.hpp>
#include <aa/channels/MicrophoneSink.hpp>
#include <aa/channels/InputSink.hpp>
#include <aa/diagnostics/Diagnostics.hpp>
#include <aa/ipc/ControlBusService.hpp>
#include <aa/ipc/ControlService.hpp>
#include <aa/ipc/DayNightSettings.hpp>
#include <aa/ipc/IdrRecovery.hpp>
#include <aa/ipc/InputChannel.hpp>
#include <aa/ipc/InputSocket.hpp>
#include <aa/ipc/PairingGate.hpp>
#include <aa/ipc/TestVideoUiConfig.hpp>
#include <aa/ipc/VideoChannel.hpp>
#include <aa/ipc/VideoSocket.hpp>
#include <aa/protocol/Messages.hpp>
#include <aa/protocol/Protocol.hpp>
#include <aa/config/VideoProfiles.hpp>
#include <aa/session/Events.hpp>
#include <aa/session/Session.hpp>
#include <aa/transport/TlsTransport.hpp>
#include <aa/trust/PairingPolicy.hpp>
#include <aa/trust/Store.hpp>

#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <utility>
#include <optional>
#include <stop_token>
#include <string>
#include <system_error>
#include <thread>
#include <variant>
#include <vector>

#include <signal.h>
#include <sys/prctl.h>
#include "../ScreenGate.hpp"
#include "VideoOutlet.hpp"
#include "StdoutLog.hpp"
#include "AvCreditJson.hpp"

namespace {

using aa::core::Milliseconds;
using aa::wired_receiver::VideoOutlet;

std::atomic<bool> g_running{true};
// A process-level stop (signal): never resume a session after it.
std::atomic<bool> g_shutdown{false};
std::atomic<bool> g_managed_idr{false};
// Apply now (#221), from the supervisor's handoff channel (main thread) to
// the session thread.
std::atomic<bool> g_forced_keyframe{false};
std::mutex g_live_insets_mutex;
std::optional<aa::tools::VideoHandoffInsets> g_live_insets;

void log_line(const std::string &json) {
    auto *writer = aa::wired_receiver::active_stdout_log.load();
    if (!writer) { std::abort(); }
    if (writer->submit(json)) { g_running.store(false); }
}

// Phone-driven media telemetry (audit L13): rate-limited per kind and never
// blocks the calling media thread on the stdout sink. Dropped records are
// counted and reported in-band as media_telemetry_dropped.
void log_media(std::string_view kind, const std::string &json) {
    auto *writer = aa::wired_receiver::active_stdout_log.load();
    if (!writer) { std::abort(); }
    if (writer->submit_media(kind, aa::wired_receiver::with_emit_ns(json))) { g_running.store(false); }
}

// Every non-blocking record carries its emission time ("emit_ns", CLOCK_MONOTONIC
// at the source, #90 review): a record the log delivers late still tells a
// timing gate when it happened, never when it reached stdout.

// Steady-state runtime and control records that no gate keys state on (#90):
// never blocks a media, audio, or control thread on a full queue behind a
// stalled stdout sink. Dropped records are counted and reported in-band as
// runtime_log_dropped.
void log_runtime(const std::string &json) {
    auto *writer = aa::wired_receiver::active_stdout_log.load();
    if (!writer) { std::abort(); }
    if (writer->submit_runtime(aa::wired_receiver::with_emit_ns(json))) { g_running.store(false); }
}

// One-shot lifecycle / state-transition / control records that the projection
// collector and drive smoke key state on (`active`, runtime `err`,
// audio_stall_bypass begin/end, sink reopen, idr_*): never blocks the caller and
// is never dropped for backpressure. A full queue parks the record in the log's
// single pending_lossless FIFO; overflowing it latches ENOBUFS and stops the
// receiver (StdoutLog::submit_pending).
void log_line_nonblocking(const std::string &json) {
    auto *writer = aa::wired_receiver::active_stdout_log.load();
    if (!writer) { std::abort(); }
    if (writer->submit_pending(aa::wired_receiver::with_emit_ns(json))) { g_running.store(false); }
}

aa::audio::AudioTelemetryCallbacks wired_telemetry() {
    return {log_line, log_media, log_line_nonblocking};
}

// Run provenance (#60): the routing element a route actually uses, logged at
// the first open and again after every successful sink reopen (an automatic
// backend can select a different element on reopen).
void log_sink_selected(const aa::audio::SinkReport &selected, std::string_view origin) {
    aa::audio::log_sink_selected(selected, origin, wired_telemetry());
}

void on_signal(int) {
    g_shutdown.store(true);
    g_running.store(false);
}
void on_managed_idr(int) { g_managed_idr.store(true); }

// The handler only publishes the shutdown flag. A normal thread wakes USB waits,
// even if the D-Bus dispatcher is inside a synchronous ForgetPhone call.
std::jthread cancel_open_on_shutdown(aa::core::CancellationSource &source) {
    return std::jthread([&source](const std::stop_token &stop) {
        std::mutex mutex;
        std::condition_variable_any cv;
        std::unique_lock lock(mutex);
        while (g_running.load() && !stop.stop_requested()) {
            cv.wait_for(lock, stop, std::chrono::milliseconds{25}, [] { return false; });
        }
        if (!g_running.load()) {
            source.request_stop();
        }
    });
}

using aa::audio::AudioDispatchObservation;
using aa::audio::AudioFailureOrigin;
using aa::audio::AudioRejectionSnapshot;
using aa::audio::FailureContext;
using aa::audio::IdleDisposition;
using aa::audio::WorkerAdmission;
using aa::audio::WorkerFailureObservation;
using aa::audio::WorkerIdleObservation;
using aa::audio::WorkerQueueObservation;
using aa::audio::WorkerSuccessfulStep;
using aa::audio::audio_failure_event_json;
using aa::audio::worker_admission_json;
using aa::app::poll_error_json;

class StdoutDiagnostics final : public aa::diagnostics::DiagnosticSink {
  public:
    // Only periodic transport_stats is droppable. Every other diag kind is a
    // rare state record a gate reads (session_state_changed and reconnect for
    // no_session_drop and recovery-QA dip/retry attribution, decode_stats,
    // pairing, capability, helper calls), so it goes through the lossless slot.
    void emit_json(std::string_view redacted_json) override {
        auto line = aa::diagnostics::diag_event_json(redacted_json);
        if (redacted_json.starts_with("{\"kind\":\"transport_stats\"")) {
            log_runtime(line);
        } else {
            log_line_nonblocking(line);
        }
    }
};

class StorePhones final : public aa::ipc::PhoneDirectory {
  public:
    explicit StorePhones(aa::app::WiredPhoneControl &control) : control_(control) {}

    [[nodiscard]] aa::core::Result<void> forget(aa::core::PhoneId phone) override {
        return control_.forget(phone);
    }
    [[nodiscard]] aa::core::Result<std::vector<std::map<std::string, std::string>>> list_phones()
        const override {
        return control_.list_phones();
    }
    std::optional<aa::helper::RevocationV1> take_revocation_v1() override {
        return control_.take_revocation_v1();
    }
    [[nodiscard]] aa::core::Result<void> pairing_requested(aa::core::PairingRequestId) override {
        return aa::Error{aa::ErrorCode::invalid_argument};
    }
    [[nodiscard]] aa::core::Result<aa::core::PhoneId>
    pairing_confirmed(aa::core::PairingRequestId) override {
        return aa::Error{aa::ErrorCode::invalid_argument};
    }
    void pairing_cancelled(aa::core::PairingRequestId) override {}
    [[nodiscard]] std::vector<aa::core::PairingRequestId> reap_expired() override { return {}; }
    [[nodiscard]] std::vector<aa::core::PairingRequestId> take_invalidated_pairings() override {
        return {};
    }

  private:
    aa::app::WiredPhoneControl &control_;
};

class ConcreteAudioRenderWorker final : public aa::audio::AudioRenderWorker {
  public:
    explicit ConcreteAudioRenderWorker(
        aa::audio::RouterConfig config,
        OpenRouter open = aa::audio::AudioRouter::open,
        IdleClock idle_clock = aa::audio::AudioRenderWorker::monotonic_now)
        : aa::audio::AudioRenderWorker(std::move(config), wired_telemetry(),
                                       std::move(open), std::move(idle_clock)) {}
};


// ForgetPhone and ListPhones between two standalone sessions, when no session
// owns the store: synchronous on the dispatch thread, from the file on disk.
class IdlePhones final : public aa::ipc::PhoneDirectory {
  public:
    void bind(std::filesystem::path path) { path_ = std::move(path); }

    [[nodiscard]] aa::core::Result<void> forget(aa::core::PhoneId phone) override {
        aa::trust::ApprovedPhoneStore store{path_};
        if (auto loaded = store.load(); !loaded) return loaded.error();
        std::optional<aa::helper::RevocationV1> snapshot;
        for (const auto &entry : store.phones()) {
            if (entry.phone_id == phone) snapshot = aa::helper::RevocationV1{entry.phone_id, entry.identity};
        }
        auto result = store.forget_phone(phone);
        if (result.has_value() || result.error().code() == aa::ErrorCode::trust_store_not_durable) {
            revocation_ = std::move(snapshot);
        }
        return result;
    }
    [[nodiscard]] aa::core::Result<std::vector<std::map<std::string, std::string>>> list_phones()
        const override {
        aa::trust::ApprovedPhoneStore store{path_};
        if (auto loaded = store.load(); !loaded) return loaded.error();
        return aa::trust::list_approved_phones(store);
    }
    std::optional<aa::helper::RevocationV1> take_revocation_v1() override {
        return std::exchange(revocation_, std::nullopt);
    }
    [[nodiscard]] aa::core::Result<void> pairing_requested(aa::core::PairingRequestId) override {
        return aa::Error{aa::ErrorCode::invalid_argument};
    }
    [[nodiscard]] aa::core::Result<aa::core::PhoneId>
    pairing_confirmed(aa::core::PairingRequestId) override {
        return aa::Error{aa::ErrorCode::invalid_argument};
    }
    void pairing_cancelled(aa::core::PairingRequestId) override {}
    [[nodiscard]] std::vector<aa::core::PairingRequestId> reap_expired() override { return {}; }
    [[nodiscard]] std::vector<aa::core::PairingRequestId> take_invalidated_pairings() override {
        return {};
    }

  private:
    std::filesystem::path path_{};
    std::optional<aa::helper::RevocationV1> revocation_{};
};

// The bus outlives each session, so its directory follows the current one:
// the session's (or the enrolment's) while a session runs, IdlePhones between.
class SwitchablePhones final : public aa::ipc::PhoneDirectory {
  public:
    void attach(aa::ipc::PhoneDirectory &directory) { current_ = &directory; }
    void detach() { current_ = nullptr; }
    IdlePhones &idle() { return idle_; }

    [[nodiscard]] aa::core::Result<void> forget(aa::core::PhoneId phone) override {
        return now().forget(phone);
    }
    [[nodiscard]] aa::core::Result<std::vector<std::map<std::string, std::string>>> list_phones()
        const override {
        return now().list_phones();
    }
    std::optional<aa::helper::RevocationV1> take_revocation_v1() override {
        return now().take_revocation_v1();
    }
    [[nodiscard]] aa::core::Result<void> pairing_requested(aa::core::PairingRequestId request) override {
        return now().pairing_requested(request);
    }
    [[nodiscard]] aa::core::Result<aa::core::PhoneId>
    pairing_confirmed(aa::core::PairingRequestId request) override {
        return now().pairing_confirmed(request);
    }
    aa::core::Result<aa::core::PhoneId> poll_approval() override {
        return now().poll_approval();
    }
    void abandon_approval() override { now().abandon_approval(); }
    aa::core::Result<void> validate_pairing(aa::core::PairingRequestId request) override {
        return now().validate_pairing(request);
    }
    std::optional<aa::core::PhoneId> committed_pairing() const override {
        return now().committed_pairing();
    }
    void pairing_cancelled(aa::core::PairingRequestId request) override {
        now().pairing_cancelled(request);
    }
    [[nodiscard]] std::vector<aa::core::PairingRequestId> reap_expired() override {
        return now().reap_expired();
    }
    [[nodiscard]] std::vector<aa::core::PairingRequestId> take_invalidated_pairings() override {
        return now().take_invalidated_pairings();
    }
    aa::core::Result<void> note_wireless_candidate(const aa::helper::PeerIdentity &peer) override {
        return now().note_wireless_candidate(peer);
    }
    bool same_wireless_identity(const aa::helper::PeerIdentity &a,
                                const aa::helper::PeerIdentity &b) const override {
        return now().same_wireless_identity(a, b);
    }
    std::optional<aa::helper::PeerIdentity> wireless_identity(aa::core::PhoneId phone) const override {
        return now().wireless_identity(phone);
    }
    std::optional<std::vector<aa::helper::PeerIdentity>> approved_wireless() const override {
        return now().approved_wireless();
    }
    std::optional<aa::helper::PeerIdentity>
    pairing_wireless_identity(aa::core::PairingRequestId request) const override {
        return now().pairing_wireless_identity(request);
    }
    std::optional<aa::helper::PeerIdentity>
    take_expired_wireless_identity(aa::core::PairingRequestId request) override {
        return now().take_expired_wireless_identity(request);
    }
    std::optional<std::map<std::string, std::string>>
    pairing_candidate(aa::core::PairingRequestId request) override {
        return now().pairing_candidate(request);
    }
    bool presents_candidates() const override { return now().presents_candidates(); }

  private:
    aa::ipc::PhoneDirectory &now() const { return current_ ? *current_ : idle_; }
    aa::ipc::PhoneDirectory *current_{};
    mutable IdlePhones idle_{};
};

// Standalone wired with the control bus (#240 review P2-1): the bus and the
// consumer registration outlive each wired session. A consumer stop ends the
// session (StopProjection, or UnregisterConsumer / owner loss after a
// StartProjection); the receiver then waits for the next StartProjection and
// opens a fresh session. A signal, the --duration-ms deadline or a failure
// still ends the process as before.
struct ResumableControl final {
    aa::ipc::RandomPairingIdSource ids{};
    SwitchablePhones phones{};
    std::optional<aa::config::ContentMargins> margins{};
    // SetDayNight for this process (#221): kept across sessions, not saved.
    aa::ipc::DayNightSettings day_night{};
    std::optional<aa::ipc::ControlBusService> bus{};
    std::atomic<bool> link_live{false};
    bool consumer_stopped{false};
    std::optional<std::chrono::steady_clock::time_point> deadline{};
    std::optional<aa::tools::RunRecord> record{}; // one run per session

    // The session's link is live and a consumer stop ends it.
    bool stop_session() {
        if (!link_live.exchange(false)) return false;
        consumer_stopped = true;
        g_running.store(false);
        return true;
    }
};

// Default routing element (#60, #80): pulsesink via pipewire-pulse. On the
// target (PipeWire 1.0.5, Ubuntu noble) pipewiresink has no rate control and
// degrades after ~1.5-2.3 h of continuous playback into ~340 ms blocks, with no
// fixed PipeWire packaged for noble; pulsesink ran clean side by side and is
// the default and only supported real-time route (automatic also selects
// pulsesink; explicit pipewire is refused at startup).
aa::audio::RouterConfig pcm_router_config(
    aa::audio::SinkBackend backend = aa::audio::SinkBackend::pulse,
    aa::core::Nanoseconds playout_depth = aa::audio::kWiredPlayoutDepth,
    aa::core::Nanoseconds catch_up_watermark = aa::core::Nanoseconds{0}) {
    return aa::audio::pcm_router_config(backend, wired_telemetry(), playout_depth, catch_up_watermark);
}

// Backend-supported video profiles, preferred first. The first is the primary
// profile: --screen-* pixel quantities are given in its pixels and scaled to
// the others (aa::config::Screen).
std::vector<aa::protocol::ServiceDescriptor>
service_descriptors(const aa::input::CapabilityDescriptor &input,
                    const aa::config::Screen &screen = {},
                    const std::vector<aa::protocol::VideoProfile>& profiles = aa::config::default_video_profiles()) {
    const aa::protocol::VideoConfiguration video{profiles,
                                                 screen};
    const aa::protocol::AudioConfiguration media_audio{{{48000, 16, 2}}};
    const aa::protocol::AudioConfiguration voice_audio{{{16000, 16, 1}}};
    aa::protocol::SensorConfiguration sensors;
    if (input.night_mode() == aa::input::NightModePolicy::manual) {
        sensors.kinds.push_back(aa::protocol::SensorKind::night_mode);
    }
    for (const auto kind : input.vehicle_sensors()) {
        // The capability vocabulary follows the pinned sensor kinds from
        // location (1) to toll card (22); unsupported kinds fail validation.
        sensors.kinds.push_back(static_cast<aa::protocol::SensorKind>(
            static_cast<std::int32_t>(kind) + 1));
    }
    return {
        {aa::protocol::ServiceKey{99}, aa::protocol::ChannelRole::video, video},
        {aa::protocol::ServiceKey{100}, aa::protocol::ChannelRole::media_audio, media_audio},
        {aa::protocol::ServiceKey{101}, aa::protocol::ChannelRole::guidance_audio, voice_audio},
        {aa::protocol::ServiceKey{102}, aa::protocol::ChannelRole::system_audio, voice_audio},
        {aa::protocol::ServiceKey{104}, aa::protocol::ChannelRole::input,
         aa::protocol::ButtonConfiguration{input.keycodes()}},
        {aa::protocol::ServiceKey{105}, aa::protocol::ChannelRole::sensors, sensors},
        {aa::protocol::ServiceKey{106}, aa::protocol::ChannelRole::microphone,
         aa::protocol::MicrophoneConfiguration{{16000, 16, 1}}},
    };
}

using aa::app::register_av_sinks;
using aa::app::service_audio_completions;

using PhoneAudio = aa::tools::PhoneAudio<aa::tools::AudioRelayClient>;

// A credit comes back from the supervisor while the phone waits for it, so the
// wait on USB is short then. Otherwise it only has to notice a focus answer.
aa::core::Result<bool> receive_with_relay(aa::app::WiredSession &session, PhoneAudio &sound,
                                          const VideoOutlet &video) {
    const std::chrono::milliseconds wait{sound.owes() || video.has_pending() ? 5 : 20};
    auto received = session.poll_transport(aa::core::Deadline::Clock::now() + wait);
    sound.poll();
    if (auto serviced = sound.service(session); !serviced) return serviced.error();
    return received;
}

aa::core::Result<bool> receive_with_audio(aa::app::WiredSession &session,
                                         ConcreteAudioRenderWorker &audio,
                                         const VideoOutlet *video = nullptr) {
    const bool had_audio = audio.outstanding();
    const bool has_pending_video = video != nullptr && video->has_pending();
    if (auto serviced = service_audio_completions(session, audio); !serviced) {
        return serviced.error();
    }
    auto received = (had_audio || audio.outstanding() || has_pending_video)
        ? session.poll_transport(aa::core::Deadline::Clock::now() + std::chrono::milliseconds{5})
        : session.poll_transport();
    if (auto serviced = service_audio_completions(session, audio); !serviced) {
        return serviced.error();
    }
    return received;
}

using aa::tools::append_screen_insets;
using aa::tools::screen_description_event;

std::string live_ui_config_event(aa::channels::AvSink::UiConfigEvent event,
                                 const aa::protocol::VideoUiConfig& config) {
    using Event = aa::channels::AvSink::UiConfigEvent;
    std::string_view outcome;
    switch (event) {
    case Event::sent: outcome = "sent"; break;
    case Event::peer_update: outcome = "peer_update"; break;
    case Event::malformed_peer_update: outcome = "malformed_peer_update"; break;
    case Event::peer_stopped_video: outcome = "peer_stopped_video"; break;
    case Event::peer_session_unsupported: outcome = "peer_session_unsupported"; break;
    }
    auto line = std::string{"{\"event\":\"live_ui_config\",\"outcome\":\""};
    line.append(outcome).append("\"");
    append_screen_insets(line, "margins", config.margins);
    append_screen_insets(line, "content_insets", config.content_insets);
    append_screen_insets(line, "stable_content_insets", config.stable_content_insets);
    line += ",\"theme\":" + (config.theme ? std::to_string(*config.theme) : "null") + "}";
    return line;
}

// Asking a phone who it is switches it to accessory mode, and the phone opens a
// car session for that. End it, or the phone's next Wi-Fi session drops with it
// (#539). At most 17 s for a phone that just entered accessory mode.
void release_phone(const aa::transport::UsbDeviceSelector &selector) {
    aa::core::CancellationSource stop;
    auto watch_shutdown = cancel_open_on_shutdown(stop);
    const auto left = aa::transport::leave_accessory_mode(
        selector, {std::chrono::steady_clock::now() + std::chrono::seconds{18}, stop.get_token()},
        [] { return g_running.load(); });
    log_line("{\"event\":\"enrol_phone_released\",\"port\":\"" +
             aa::diagnostics::redact_identifier(selector.port_context) + "\",\"result\":\"" +
             std::string{left ? "ok" : aa::to_string(left.error().code())} + "\"}");
}

// Managed wired approval (#455): the supervisor's enrolment probe. Switch the
// phone on `port` to accessory mode, let the store decide, return the phone to
// phone mode and stop. Nothing here starts a session, opens audio or video, or
// touches the bus. A refused identity goes to the supervisor over fd 3 (never to
// a log) before the phone is returned. Exit 3: refused and reported; 0: admitted;
// 1: no candidate (not an AOA phone, I/O failure, timeout).
int run_enrol_probe(const std::string &port, const aa::trust::ApprovedPhoneStore &store) {
    if (!aa::tools::validate_video_handoff_fd(3)) {
        log_line("{\"event\":\"err\",\"detail\":\"socket\"}");
        return 1;
    }
    aa::transport::UsbDeviceSelector selector{};
    selector.port_context = port;
    const aa::transport::AoaAccessoryInfo accessory{};
    const auto redacted_port = aa::diagnostics::redact_identifier(port);
    log_line("{\"event\":\"enrol_probe\",\"port\":\"" + redacted_port + "\"}");
    aa::trust::WiredIdentity attempted{};
    aa::core::CancellationSource stop;
    auto watch_shutdown = cancel_open_on_shutdown(stop);
    // The phone starts in phone mode: the supervisor returns one that is not
    // first. With release_phone() this stays within the probe_timeout.
    aa::core::Deadline budget{std::chrono::steady_clock::now() + std::chrono::seconds{10}, stop.get_token()};
    aa::transport::AoaRecovery recovery;
    recovery.may_reset = [] { return g_running.load(); };
    // The link, if any, is closed here.
    const auto error = [&]() -> std::optional<aa::ErrorCode> {
        const auto link = aa::app::open_wired_link(selector, accessory, store, budget, &attempted, &recovery);
        if (link) return std::nullopt;
        return link.error().code();
    }();
    if (!error) {
        log_line("{\"event\":\"enrol_probe_result\",\"result\":\"admitted\"}");
        release_phone(selector);
        return 0;
    }
    if (*error == aa::ErrorCode::transport_unauthorized_peer &&
        !attempted.port_context.empty() && aa::trust::validated_wired_phone_key(attempted) &&
        aa::tools::send_enrol_candidate(3, attempted)) {
        log_line("{\"event\":\"enrol_probe_result\",\"result\":\"refused\",\"phone_id\":\"" +
                 aa::trust::redacted_label(aa::trust::TransportIdentity{attempted}) + "\"}");
        release_phone(selector);
        return 3;
    }
    log_line(std::string{"{\"event\":\"enrol_probe_result\",\"result\":\"none\",\"code\":\""} +
             std::string{aa::to_string(*error)} + "\"}");
    release_phone(selector);
    return 1;
}

// #133: serve the control contract on this (store-owner) thread while the
// refused phone may be approved by the registered consumer. Nothing is
// approved here; only the consumer's explicit confirm writes the store. The
// loop ends on the enrolment's own completion result, never on store
// admission: a committed-but-not-durable approval admits in memory yet is not
// a completed enrolment (#141 B2), so it logs wired_enrolment_not_durable and
// exits 1.
int run_wired_enrolment(aa::ipc::ControlBusService &bus, aa::app::WiredEnrolment &enrolment,
                        const aa::trust::WiredIdentity &refused,
                        std::chrono::steady_clock::time_point deadline) {
    const std::string label = aa::trust::redacted_label(aa::trust::TransportIdentity{refused});
    const auto window = std::chrono::milliseconds{aa::app::WiredEnrolment::kCandidateFreshness.count};
    const auto until = std::min(deadline, std::chrono::steady_clock::now() + window);
    log_line("{\"event\":\"wired_enrolment_open\",\"phone_id\":\"" + label +
             "\",\"window_ms\":" + std::to_string(window.count()) + "}");
    while (g_running.load() && !enrolment.completion() && std::chrono::steady_clock::now() < until) {
        const auto left = std::chrono::ceil<std::chrono::milliseconds>(
            until - std::chrono::steady_clock::now()).count();
        const auto step = bus.cycle(Milliseconds{std::clamp<std::int64_t>(left, 1, 1000)});
        if (!step.has_value()) {
            log_line("{\"event\":\"err\",\"detail\":\"dbus\"}");
            break;
        }
        // A yes on a slow disk (#90) can outlast the window, or a stop request.
        if (!bus.settle_approval([] { return !g_running.load(); })) {
            log_line("{\"event\":\"err\",\"detail\":\"approval_result_unknown\"}");
            break;
        }
    }
    const auto completion = enrolment.completion();
    enrolment.close();
    // Close any request still outstanding (PairingClosed) before leaving.
    bus.service().refresh_consumer_owner();
    if (completion && !completion->durable) {
        log_line("{\"event\":\"wired_enrolment_not_durable\",\"phone_id\":\"" + label +
                 "\",\"detail\":\"store directory sync failed; approval may not survive a crash\"}");
        return 1;
    }
    if (completion) {
        log_line("{\"event\":\"wired_enrolment_approved\",\"phone_id\":\"" + label +
                 "\",\"next\":\"replug the phone, then start the receiver again\"}");
        return 0;
    }
    log_line("{\"event\":\"wired_enrolment_closed\",\"phone_id\":\"" + label + "\"}");
    return 3;
}

const char *const kUsage =
    "usage: aa-wired-receiver --port <usb-port-context> [--store PATH]\n"
    "                         [--video-socket PATH] [--input-socket PATH]\n"
    "                         [--duration-ms N] [--reconnect-ms N] [--no-bus]\n"
    "                         [--require-video-consumer] [--wired-enrolment]\n"
    "                         [--screen-<field> N]... [--screen-experimental-geometry]\n"
    "                         [--test-only-live-ui-config] [--night-mode day|night]\n"
    "                         [--driving-limits on|off]\n"
    "                         [--audio-sink pulse|pipewire|automatic]\n"
    "                         [--audio-playout-ms N] [--video-delay-ms N|match]\n"
    "                         [--video-pacing on|off]\n"
    "                         [--audio-catch-up-watermark-ms N]\n"
    "                         [--require-usb-serial SERIAL]\n"
    "  runs the wired session over USB/AOA with TrustStore admission;\n"
    "  the approved-phones store must already contain the phone (fail closed).\n"
    "  --reconnect-ms bounds recovery from link loss to active\n"
    "  (1..120000 ms, default 30000).\n"
    "  --wired-enrolment: when admission refuses the phone, keep the D-Bus\n"
    "  contract up for 120 s so the registered consumer can approve that exact\n"
    "  refused phone (RequestAddPhone, GetPairingCandidate, then\n"
    "  ConfirmPhonePairing = yes or CancelPhonePairing = no; aa-wired-enrol is\n"
    "  the terminal reference). An approval exits 0 (restart to connect); no\n"
    "  approval exits 3. Needs the bus (not with --no-bus).\n"
    "  --require-usb-serial pins the run to one physical phone: the first link\n"
    "  and every reconnect must carry this pre-switch USB serial (the adb\n"
    "  serial), else err code phone_serial_mismatch and exit 3 (qualification).\n"
    "  --require-video-consumer defers upstream negotiation until a video\n"
    "  consumer has been accepted and installed (bounded, fail closed).\n"
    "  --audio-sink picks the routing element (default pulse: pulsesink via\n"
    "  pipewire-pulse; automatic: pulsesink; pipewire: refused because\n"
    "  pipewiresink has no rate control on PipeWire 1.0.5 / Ubuntu noble and\n"
    "  degrades after 1.5-2.3 h; use pulse).\n"
    "  --audio-playout-ms N: wired audio playout buffer in ms: chunks play back\n"
    "  to back N ms after the arrival that anchored the stream (default 60, max\n"
    "  180; 0 = legacy arrival-time model).\n"
    "  --video-delay-ms N|match: hold video before forwarding it so it stays\n"
    "  aligned with audio (default match: follow the audio playout offset,\n"
    "  starting at --audio-playout-ms; N: fixed 0..180, needs --audio-playout-ms\n"
    "  > 0 when N > 0).\n"
    "  --video-pacing on|off: release held video by the phone's timestamps\n"
    "  instead of its arrival times (default off).\n"
    "  --audio-catch-up-watermark-ms N: post-stall catch-up watermark in ms\n"
    "  (0 disables catch-up, default 0; else 20..200; needs --audio-playout-ms 0).\n"
    "  --night-mode day|night: the night-mode sensor value reported when the\n"
    "  phone asks (default day). With the bus, SetDayNight changes it live.\n"
    "  --driving-limits on|off: let Android Auto lock typing and scrolling while\n"
    "  the car moves (default off: the phone is told nothing is restricted, and\n"
    "  shared GNSS fixes go without speed).\n"
    "  --screen-<field> N describes the panel in service discovery. Fields:\n"
    "  density (120|160|240|320|480|640), real-density, pixel-aspect-ratio-e4,\n"
    "  decoder-additional-depth, theme (0|1|2), width-margin, height-margin,\n"
    "  {margins,content-insets,stable-content-insets}-{top,bottom,left,right}.\n"
    "  --decoder software|hardware|auto; --list-video-capabilities\n"
    "  --idr-recovery auto|nudge|transition  IDR recovery strategy (default auto)\n"
    "  --video-profiles WxH@FPS:CODEC,... (default 1280x720@30:h264,800x480@30:h264)\n"
    "  --exact-video-profiles offer only --video-profiles without appending the\n"
    "  1280x720@30:h264 fallback profile. H.264 profiles at 2560x1440 and above\n"
    "  are dropped (phones refuse them, #405); an exact list left empty exits 2.\n"
    "  Pixel values are in the first offered profile pixels (default\n"
    "  1280x720 (primary profile)) and scaled to every fallback offer. width-margin, height-margin, margins-* and a\n"
    "  pixel-aspect-ratio-e4 other than 10000 need --screen-experimental-geometry:\n"
    "  the display does not crop or map touch for them yet. See ARCHITECTURE.md.\n"
    "  exit codes: 0 clean stop, 1 runtime failure, 2 usage error, 3 blocked,\n"
    "  4 stdout isolation failed (fd 1 unusable at start).\n";

int receiver_session(int argc, char **argv, ResumableControl &resumable) {
    auto video_profiles = aa::config::default_video_profiles();
    bool exact_video_profiles = false;
    auto video_decoder = aa::consumer::DecodeBackend::software;
    auto idr_strategy = aa::ipc::IdrRecoveryStrategy::auto_escalate;
    aa::config::Screen screen;
    bool experimental_geometry = false;
    bool test_live_ui_config = false;
    std::optional<bool> night_mode_option;
    bool driving_limits = false;
    std::string port;
    std::string store_path;
    std::string video_socket = aa::ipc::production_video_socket_path().value;
    std::string input_socket = aa::ipc::production_input_socket_path().value;
    std::int64_t duration_ms = 0;
    std::int64_t reconnect_ms = 30'000;
    bool no_bus = false;
    pid_t supervisor_pid = 0;
    aa::core::PhoneId managed_phone{};
    bool require_video_consumer = false;
    bool managed_screen_gate = false;
    bool wired_enrolment = false;
    bool enrol_probe = false;
    bool return_only = false;
    std::string required_usb_serial;
    aa::audio::SinkBackend audio_backend = aa::audio::SinkBackend::pulse;
    aa::tools::PlayoutOptions playout{
        aa::audio::kWiredPlayoutDepth.count / 1'000'000, 0, std::nullopt};
    for (int index = 1; index < argc; ++index) {
        if (std::strcmp(argv[index], "--port") == 0 && index + 1 < argc) {
            port = argv[++index];
        } else if (std::strcmp(argv[index], "--screen-experimental-geometry") == 0) {
            experimental_geometry = true;
        } else if (std::strcmp(argv[index], "--test-only-live-ui-config") == 0) {
            test_live_ui_config = true;
        } else if (std::strcmp(argv[index], "--night-mode") == 0 && index + 1 < argc) {
            const auto mode = aa::ipc::DayNightSettings::parse(argv[++index]);
            if (!mode) {
                std::fputs("invalid --night-mode\n", stderr);
                return 2;
            }
            night_mode_option = *mode == aa::ipc::DayNightSettings::Mode::night;
        } else if (std::strcmp(argv[index], "--driving-limits") == 0 && index + 1 < argc) {
            if (!aa::tools::parse_on_off(argv[++index], driving_limits)) {
                std::fputs("invalid --driving-limits\n", stderr);
                return 2;
            }
        } else if (std::string_view{argv[index]}.starts_with("--screen-")) {
            const auto field = std::string_view{argv[index]}.substr(9);
            if (index + 1 >= argc || !aa::config::parse_screen_option(screen, field, argv[++index])) {
                std::fprintf(stderr, "invalid screen field: %.*s\n", static_cast<int>(field.size()), field.data());
                return 2;
            }
        } else if (std::strcmp(argv[index], "--store") == 0 && index + 1 < argc) {
            store_path = argv[++index];
        } else if (std::strcmp(argv[index], "--list-video-capabilities") == 0) {
            return aa::tools::write_all(aa::tools::json_fd(), aa::tools::list_video_capabilities()) ? 0 : 1;
        } else if (std::strcmp(argv[index], "--decoder") == 0 && index + 1 < argc) {
            if (!aa::tools::parse_decoder(argv[++index],video_decoder)) { std::fputs("invalid --decoder\n",stderr); return 2; }
        } else if (std::strcmp(argv[index], "--idr-recovery") == 0 && index + 1 < argc) {
            if (!aa::ipc::parse_idr_recovery_strategy(argv[++index], idr_strategy)) {
                std::fputs("invalid --idr-recovery\n", stderr);
                return 2;
            }
        } else if (std::strcmp(argv[index], "--video-profiles") == 0 && index + 1 < argc) {
            if (!aa::config::parse_video_profiles_option(argv[++index], video_profiles)) {
                std::fputs("invalid --video-profiles\n", stderr);
                return 2;
            }
        } else if (std::strcmp(argv[index], "--exact-video-profiles") == 0) {
            exact_video_profiles = true;
        } else if (std::strcmp(argv[index], "--video-socket") == 0 && index + 1 < argc) {
            video_socket = argv[++index];
        } else if (std::strcmp(argv[index], "--input-socket") == 0 && index + 1 < argc) {
            input_socket = argv[++index];
        } else if (std::strcmp(argv[index], "--duration-ms") == 0 && index + 1 < argc) {
            duration_ms = std::strtoll(argv[++index], nullptr, 10);
        } else if (std::strcmp(argv[index], "--reconnect-ms") == 0 && index + 1 < argc) {
            const std::string_view value{argv[++index]};
            const auto end = value.data() + value.size();
            const auto [ptr, ec] = std::from_chars(value.data(), end, reconnect_ms);
            if (ec != std::errc{} || ptr != end || reconnect_ms < 1 || reconnect_ms > 120'000) {
                std::fputs("invalid --reconnect-ms\n", stderr);
                return 2;
            }
        } else if (std::strcmp(argv[index], "--managed-phone-id") == 0 && index + 1 < argc) {
            const std::string_view value{argv[++index]};
            if (!aa::tools::parse_uint64_strict(value, managed_phone.value) ||
                managed_phone.value == 0 || managed_phone.value > aa::trust::kMaxPhoneId) {
                return 2;
            }
        } else if (std::strcmp(argv[index], "--managed-by") == 0 && index + 1 < argc) {
            const std::string_view value{argv[++index]};
            const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(),
                                                       supervisor_pid);
            if (error != std::errc{} || end != value.data() + value.size() || supervisor_pid <= 1) {
                return 2;
            }
        } else if (std::strcmp(argv[index], "--no-bus") == 0) {
            no_bus = true;
        } else if (std::strcmp(argv[index], "--require-video-consumer") == 0) {
            require_video_consumer = true;
        } else if (std::strcmp(argv[index], "--managed-screen-gate") == 0) {
            managed_screen_gate = true;
        } else if (std::strcmp(argv[index], "--wired-enrolment") == 0) {
            wired_enrolment = true;
        } else if (std::strcmp(argv[index], "--managed-enrol-probe") == 0) {
            enrol_probe = true;
        } else if (std::strcmp(argv[index], "--return-only") == 0) {
            return_only = true;
        } else if (std::strcmp(argv[index], "--require-usb-serial") == 0 && index + 1 < argc) {
            required_usb_serial = argv[++index];
            if (required_usb_serial.empty()) {
                std::fputs("invalid --require-usb-serial\n", stderr);
                return 2;
            }
        } else if (std::strcmp(argv[index], "--audio-sink") == 0 && index + 1 < argc) {
            const std::string_view value{argv[++index]};
            if (value == "pulse") {
                audio_backend = aa::audio::SinkBackend::pulse;
            } else if (value == "pipewire") {
                audio_backend = aa::audio::SinkBackend::pipewire;
            } else if (value == "automatic") {
                audio_backend = aa::audio::SinkBackend::automatic;
            } else {
                std::fputs(kUsage, stderr);
                return 2;
            }
        } else if (std::strcmp(argv[index], "--audio-playout-ms") == 0 && index + 1 < argc) {
            if (!aa::tools::parse_audio_playout_ms(argv[++index], playout.audio_playout_ms)) {
                std::fputs(kUsage, stderr);
                return 2;
            }
        } else if (std::strcmp(argv[index], "--audio-catch-up-watermark-ms") == 0 &&
                   index + 1 < argc) {
            if (!aa::tools::parse_audio_catch_up_watermark_ms(
                    argv[++index], playout.audio_catch_up_watermark_ms)) {
                std::fputs(kUsage, stderr);
                return 2;
            }
        } else if (std::strcmp(argv[index], "--video-pacing") == 0 && index + 1 < argc) {
            if (!aa::tools::parse_video_pacing(argv[++index], playout.video_pacing)) {
                std::fputs(kUsage, stderr);
                return 2;
            }
        } else if (std::strcmp(argv[index], "--video-delay-ms") == 0 && index + 1 < argc) {
            if (!aa::tools::parse_video_delay_ms(argv[++index], playout.video_delay_ms)) {
                std::fputs(kUsage, stderr);
                return 2;
            }
        } else {
            std::fputs(kUsage, stderr);
            return 2;
        }
    }
#ifdef AA_MANAGED_QA
    // Only as the bench supervisor's worker.
    if (!supervisor_pid || (!enrol_probe && !managed_screen_gate)) return 2;
#endif
    if (port.empty() || duration_ms < 0 || (return_only && !enrol_probe) || (wired_enrolment && no_bus) ||
        (supervisor_pid ? (!no_bus || (enrol_probe ? managed_phone.value != 0 : !managed_phone.value) ||
                           !required_usb_serial.empty())
                        : (managed_phone.value != 0 || enrol_probe)) ||
        !aa::tools::validate_playout_options(playout)) {
        std::fputs(kUsage, stderr);
        return 2;
    }

    // Phones refuse H.264 at 1440p and above (#405): drop and log those.
    // Without --exact-video-profiles the fallback refills an empty list.
    if (aa::config::refused_screen_basis(screen, video_profiles)) {
        std::fprintf(stderr, "%.*s\n", static_cast<int>(aa::config::kRefusedScreenBasis.size()),
                     aa::config::kRefusedScreenBasis.data());
        return 2;
    }
    for (const auto& dropped : aa::config::drop_phone_refused_video_profiles(video_profiles)) {
        log_line(aa::config::video_profile_dropped_json(dropped));
    }
    if (video_profiles.empty() && exact_video_profiles) {
        std::fprintf(stderr, "%.*s\n", static_cast<int>(aa::config::kNoOfferableVideoProfiles.size()),
                     aa::config::kNoOfferableVideoProfiles.data());
        return 2;
    }
    aa::config::ensure_fallback_video_profile(video_profiles, exact_video_profiles);

    // The description is given in the primary profile's pixels and must stay
    // valid once scaled into every offered profile.
    std::vector<aa::config::ScreenExtent> extents;
    if (!supervisor_pid) {
        const auto refusal = aa::tools::unavailable_profiles(video_profiles, video_decoder);
        if (!refusal.empty()) { std::fprintf(stderr, "%s\n", refusal.c_str()); return 2; }
    }
    for (const auto &profile : video_profiles) { extents.push_back({profile.width,profile.height}); }
    if (const auto field = aa::config::invalid_offered_screen(screen, extents); !field.empty()) {
        if (field == aa::config::kSmallPaneField) {
            std::fprintf(stderr,
                         "screen margins leave too small a pane: keep at least 1/%u of the width and 1/%u "
                         "of the height of every offered stream (#335)\n",
                         aa::config::ContentMargins::kMinPaneWidthDivisor,
                         aa::config::ContentMargins::kMinPaneHeightDivisor);
        } else {
            std::fprintf(stderr, "invalid screen field: %.*s\n", static_cast<int>(field.size()), field.data());
        }
        return 2;
    }
    // Settings whose behaviour behind them does not exist yet are never
    // reachable by accident.
    const auto experimental = aa::config::experimental_screen_field(screen);
    if (test_live_ui_config && !experimental.empty()) {
        std::fputs("live UI config test requires full-width square-pixel startup geometry\n", stderr);
        return 2;
    }
    if (!experimental.empty() && !experimental_geometry) {
        std::fprintf(stderr,
                     "screen field needs --screen-experimental-geometry: %.*s (the display does not "
                     "crop or map touch for it yet)\n",
                     static_cast<int>(experimental.size()), experimental.data());
        return 2;
    }
    const auto started = std::chrono::steady_clock::now();
    if (!resumable.deadline) {
        resumable.deadline = duration_ms > 0 ? started + std::chrono::milliseconds{duration_ms}
                                             : std::chrono::steady_clock::time_point::max();
    }
    // --duration-ms bounds the whole process, across resumed sessions.
    const auto deadline = *resumable.deadline;
#ifdef AA_WIRED_RECEIVER_SHUTDOWN_TEST
    if (deadline_observation) {
        deadline_observation->cutoff = started + std::chrono::milliseconds{duration_ms};
    }
#endif
    ::signal(SIGINT, on_signal);
    ::signal(SIGTERM, on_signal);
    if (supervisor_pid) {
        // A child without its supervisor must never keep projecting. Check
        // after arming the signal to cover a parent death during exec.
        if (::prctl(PR_SET_PDEATHSIG, SIGKILL) != 0 || ::getppid() != supervisor_pid ||
            ::signal(SIGUSR1, on_managed_idr) == SIG_ERR) {
            return 3;
        }
        sigset_t idr_signal;
        ::sigemptyset(&idr_signal);
        ::sigaddset(&idr_signal, SIGUSR1);
        if (::pthread_sigmask(SIG_UNBLOCK, &idr_signal, nullptr) != 0) return 3;
    }

    std::filesystem::path store_file{};
    if (store_path.empty()) {
        auto resolved = aa::trust::ApprovedPhoneStore::default_path();
        if (!resolved.has_value()) {
            log_line("{\"event\":\"err\",\"detail\":\"trust_store_path\"}");
            return 3;
        }
        store_file = resolved.value();
    } else {
        store_file = std::filesystem::path{store_path};
    }
    aa::trust::ApprovedPhoneStore store{store_file};
    if (!store.load().has_value() || !store.usable()) {
        log_line("{\"event\":\"err\",\"detail\":\"trust_store\"}");
        return 3;
    }

    if (return_only) {
        // A phone an earlier probe left in accessory mode (#539). Asks nothing.
        aa::transport::UsbDeviceSelector selector{};
        selector.port_context = port;
        release_phone(selector);
        return 0;
    }
    if (enrol_probe) return run_enrol_probe(port, store);

    if (supervisor_pid) {
        for (const auto& phone : store.phones()) {
            if (phone.phone_id != managed_phone) continue;
            if (const auto* wired = std::get_if<aa::trust::WiredIdentity>(&phone.identity)) {
                required_usb_serial = wired->usb_serial;
            }
        }
        if (required_usb_serial.empty()) return 3;
    }

    if (store.dropped_port_only_count() != 0) {
        log_line(std::string{"{\"event\":\"trust_store_migrated_dropped_port_only\",\"count\":"} +
                 std::to_string(store.dropped_port_only_count()) + "}");
    }

    StdoutDiagnostics sink;
    aa::diagnostics::Diagnostics diagnostics{sink};
    aa::session::SteadyClock clock{};
    aa::input::CapabilityDescriptor input = aa::input::CapabilityDescriptor::bench_defaults();

    if (!resumable.record) {
        // The supervisor kills a worker that takes 750 ms to end.
        resumable.record.emplace(store_file, "wired",
                                 supervisor_pid ? std::chrono::milliseconds{200}
                                                : aa::tools::RunRecord::kExitWait,
                                 aa::tools::installed_run_marker(store_file, "wired"));
    }
    // Declared before the sound output and the sockets, so it closes the record
    // after them on every way out.
    aa::tools::RecordedRun recorded_run{*resumable.record};
    aa::audio::RouterConfig audio_config = pcm_router_config(
        audio_backend,
        aa::core::Nanoseconds{playout.audio_playout_ms * 1'000'000LL},
        aa::core::Nanoseconds{playout.audio_catch_up_watermark_ms * 1'000'000LL});
    // Managed (docs/audio-handoff.md): the supervisor hands the sound on. No
    // sound output is opened here, whatever fails.
    aa::tools::AudioRelayClient audio_relay;
    std::optional<PhoneAudio> phone_audio;
    std::optional<ConcreteAudioRenderWorker> audio_sink;
    if (managed_screen_gate) phone_audio.emplace(audio_relay, 1U, log_line_nonblocking);
    else audio_sink.emplace(audio_config);
    const auto opened = audio_sink ? audio_sink->ready() : aa::core::Result<void>{};
    // Run provenance (#60, #80): log the sink selection (including any refusal
    // cause) before failing closed on startup.
    if (const auto report = audio_sink ? audio_sink->sink_report() : aa::audio::SinkReport{};
        audio_sink && (opened || !report.cause.empty() || !report.candidates.empty())) {
        log_sink_selected(report, "open");
    }
    if (!opened) {
        log_line(std::string{"{\"event\":\"err\",\"detail\":\"audio_router\",\"code\":\""} +
                 std::string{aa::to_string(opened.error().code())} + "\"}");
        return 3;
    }

    const aa::ipc::VideoServerOptions video_options{{}, aa::ipc::current_uid()};
    const aa::ipc::InputServerOptions input_options{aa::ipc::current_uid()};
    std::optional<aa::ipc::VideoServer> video{};
    int video_handoff_fd = -1;
    struct HandoffFdGuard final {
        int fd{-1};
        ~HandoffFdGuard() {
            if (fd >= 0) ::close(fd);
        }
    } video_handoff_guard{};
    if (supervisor_pid) {
        if (!aa::tools::validate_video_handoff_fd(3)) {
            log_line("{\"event\":\"err\",\"detail\":\"socket\"}");
            return 3;
        }
        video_handoff_fd = 3;
        video_handoff_guard.fd = 3;
    } else {
        auto opened_video = aa::ipc::VideoServer::listen({video_socket}, video_options);
        if (!opened_video.has_value()) {
            log_line("{\"event\":\"err\",\"detail\":\"socket\"}");
            return 3;
        }
        video.emplace(std::move(opened_video.value()));
    }
    auto input_server = supervisor_pid ? aa::ipc::InputServer::adopt_listener(4, input_options)
                                       : aa::ipc::InputServer::listen({input_socket}, input_options);
    if (!input_server.has_value()) {
        log_line("{\"event\":\"err\",\"detail\":\"socket\"}");
        return 3;
    }

    if (!no_bus && !test_live_ui_config && !resumable.margins &&
        !screen.width_margin.value_or(0) && !screen.height_margin.value_or(0) &&
        screen.pixel_aspect_ratio_e4.value_or(10000) == 10000) {
        // The session offers video_profiles in this one fixed order (see
        // service_descriptors below), so that is the only offer to check.
        resumable.margins.emplace(screen, std::vector<aa::config::ContentMargins::Offer>{extents});
    }
    aa::app::WiredSessionConfig session_config{};
    if (resumable.margins) session_config.content_margins = &*resumable.margins;
    session_config.lifecycle.phases.negotiate = Milliseconds{15'000};
    session_config.lifecycle.wired_reconnect = Milliseconds{reconnect_ms};
    session_config.input_enabled = true;
    session_config.input = input;
    if (phone_audio) {
        session_config.on_audio_focus = [&phone_audio](auto type) { return phone_audio->phone_focus(type); };
    }
    if (test_live_ui_config) {
        session_config.on_video_ui_config = [](aa::channels::AvSink::UiConfigEvent event,
                                              const aa::protocol::VideoUiConfig& config) {
            log_line_nonblocking(live_ui_config_event(event, config));
        };
    }
    aa::app::WiredSession session{{store, clock, diagnostics}, session_config};
    aa::app::WiredPhoneControl control{store, session};
    StorePhones phones{control};
    // #133 wired enrolment: before a session owns the store (this thread runs
    // the bus until then), the bus directory is the enrolment state machine;
    // close() hands pairing refusal and ForgetPhone back to `phones`.
    aa::trust::SteadyClock enrolment_clock{};
    aa::app::WiredEnrolment enrolment{store, enrolment_clock, phones};
    if (!wired_enrolment) {
        enrolment.close();
    }
    // The bus directory follows this session until it returns.
    struct SessionDirectory final {
        ResumableControl &resumable;
        ~SessionDirectory() {
            resumable.link_live.store(false);
            // The idle directory keeps this session's store path: ListPhones
            // and ForgetPhone keep working until the next session starts.
            resumable.phones.detach();
        }
    } session_directory{resumable};
    resumable.phones.idle().bind(store_file);
    if (wired_enrolment) {
        resumable.phones.attach(enrolment);
    } else {
        resumable.phones.attach(phones);
    }
    // --night-mode is the reported default until a consumer chooses (#221).
    if (night_mode_option) {
        resumable.day_night.set_default(*night_mode_option ? aa::ipc::DayNightSettings::Mode::night
                                                            : aa::ipc::DayNightSettings::Mode::day);
    }
    aa::ipc::ControlBusService *bus = nullptr;
    if (!no_bus) {
        if (!resumable.bus) {
            auto started_bus = aa::ipc::ControlBusService::start(
                aa::ipc::ControlBusService::Config{aa::ipc::current_uid(), true},
                aa::ipc::ControlBusService::Deps{resumable.ids, resumable.phones, nullptr, {},
                                                nullptr, [&resumable] {
                                                    return resumable.stop_session();
                                                }, session_config.content_margins, false,
                                                &resumable.day_night});
            if (!started_bus.has_value()) {
                log_line("{\"event\":\"err\",\"detail\":\"dbus\"}");
                return 3;
            }
            resumable.bus.emplace(std::move(started_bus.value()));
        }
        bus = &resumable.bus.value();
    }
    log_line(screen_description_event(screen));
    // A consumer API crops what it can read: ui margins from any content
    // margin owner, stream margins only from the supervisor's (1.8.0 status
    // keys). Non-square pixels are never corrected.
    const bool square_pixels = screen.pixel_aspect_ratio_e4.value_or(10000) == 10000;
    const bool stream_margins = screen.width_margin.value_or(0) != 0 || screen.height_margin.value_or(0) != 0;
    const bool consumer_crops = square_pixels &&
        (stream_margins ? supervisor_pid != 0 : (supervisor_pid != 0 || session_config.content_margins != nullptr));
    if (!experimental.empty() && !consumer_crops) {
        log_line("{\"event\":\"screen_experimental\",\"warning\":\"" + std::string{experimental}
                 + " is advertised but the display does not crop to it and touch is not mapped through it; "
                   "expect a wrong touch mapping and a cropped or offset picture\"}");
    }
    if (!session.configure(service_descriptors(input, screen, video_profiles)).has_value()) {
        log_line("{\"event\":\"err\",\"detail\":\"configure\"}");
        return 1;
    }
    VideoOutlet video_outlet{log_line_nonblocking, log_media};
    std::chrono::milliseconds video_hold{};
    bool follow_audio_playout = false;
    if (audio_sink) {
        aa::tools::configure_video_hold(video_outlet, *audio_sink, playout, follow_audio_playout,
                                        video_hold);
    } else {
        video_hold = aa::tools::configure_idle_hold(video_outlet, playout);
    }
    if (follow_audio_playout || video_hold.count() > 0) {
        try {
            video_outlet.start_release_timer();
        } catch (const std::system_error &) {
            log_line("{\"event\":\"video_release_timer_error\",\"reason\":\"start_failed\"}");
            return 3;
        }
    }
    log_line(aa::tools::media_policy_json("wired_media_policy", playout,
                                          audio_sink ? audio_sink->credit_window() : 1U, follow_audio_playout,
                                          video_hold));
    video_outlet.set_idr_recovery({
        [&session] { return session.video_projecting(); },
        [&session] { return session.request_video_idr(); },
        {},
        [&session](bool focus_transition) { return session.request_video_idr(focus_transition); },
        idr_strategy,
    });
    aa::channels::InputSink input_sink;
    aa::channels::SensorSink sensor_sink{input, [&session](std::vector<std::byte> payload) {
        return session.send_channel_payload(aa::protocol::ChannelRole::sensors, std::move(payload));
    }};
    // Day/night (#221): the first night-mode report is the consumer's choice
    // (standalone bus), else --night-mode (the supervisor's choice for its
    // worker), else day. Later changes go from the session thread
    // (service_video_recovery), live once the phone has requested night mode.
    std::uint64_t day_night_seen = resumable.day_night.generation();
    aa::ipc::LocationSource managed_location;
    auto& location = bus ? bus->service().location() : managed_location;
    session.set_location_offer([&] { return sensor_sink.offer_location(location.declared()); });
    // Driving limits (#431): fixed for this session, before any discovery.
    sensor_sink.set_driving_limits(driving_limits);
    session.set_driving_status_offer([&] { return sensor_sink.offer_driving_status(); });
    std::atomic<int> managed_night{-1};
    // Runtime settings (#221, 1.11.0): the supervisor's live IDR recovery
    // strategy for this worker, applied on the session thread.
    std::atomic<int> managed_idr_strategy{-1};
    {
        // The consumer's choice, else --night-mode, else day.
        const bool night = resumable.day_night.night();
        sensor_sink.preset_night_mode(night);
        log_line(aa::tools::day_night_session_start_json(night));
    }
    aa::channels::MicrophoneSink microphone_sink{[&session](std::vector<std::byte> payload) {
        return session.send_channel_payload(aa::protocol::ChannelRole::microphone, std::move(payload));
    }};
    const auto av_sinks = [&]() -> aa::core::Result<void> {
        if (audio_sink) return register_av_sinks(session, video_outlet, *audio_sink);
        if (auto video = session.register_av_sink(aa::protocol::ChannelRole::video, video_outlet); !video) return video;
        return phone_audio->register_sinks(session);
    }();
    if (!av_sinks.has_value() ||
        !session.register_sink(aa::protocol::ChannelRole::microphone, microphone_sink).has_value() ||
        !session.register_sink(aa::protocol::ChannelRole::input, input_sink).has_value() ||
        !session.register_sink(aa::protocol::ChannelRole::sensors, sensor_sink).has_value()) {
        log_line("{\"event\":\"err\",\"detail\":\"sink\"}");
        return 1;
    }

    aa::transport::UsbDeviceSelector selector{};
    selector.port_context = port;
    aa::transport::AoaAccessoryInfo accessory{};
    const auto redacted_port = aa::diagnostics::redact_identifier(port);
    log_line("{\"event\":\"connecting\",\"port\":\"" + redacted_port + "\"}");
    const auto log_reset = [&](std::string_view status) {
        log_line_nonblocking("{\"event\":\"diag\",\"detail\":\"aoa_reset\",\"port\":\"" +
                             redacted_port + "\",\"status\":\"" + std::string{status} + "\"}");
    };

    // Per-link cipher (P1-B/P1-C): the initial attach AND every reconnect build
    // a FRESH cipher bound to the identity the TrustStore admitted for THIS
    // link - never the prior link's cipher object and never the initially
    // captured trust predicate. The predicate re-checks the store on each
    // handshake step, so a mid-handshake revoke fails closed.
    auto bind_link_cipher = [&session, &store](const aa::trust::PhoneIdentity &phone) -> bool {
        auto cipher = aa::transport::make_client_handshake_cipher(
            [&store, phone] { return store.lookup(phone) == aa::trust::Decision::approved; });
        if (!cipher) {
            return false;
        }
        session.attach_cipher(std::move(cipher));
        return true;
    };

    // --require-usb-serial: the admitted link must be the one expected phone.
    // Checked on the admitted identity, before any session use of the link.
    auto pinned = [&required_usb_serial](const aa::trust::PhoneIdentity &phone) {
        return required_usb_serial.empty() ||
               aa::trust::wired_key_usb_serial(phone.key) == required_usb_serial;
    };
    constexpr std::string_view kSerialMismatch =
        "{\"event\":\"err\",\"detail\":\"link\",\"code\":\"phone_serial_mismatch\"}";

    aa::trust::WiredIdentity attempted_identity{};
    auto first_link = [&] {
        aa::core::CancellationSource startup_stop;
        auto watch_shutdown = cancel_open_on_shutdown(startup_stop);
        aa::core::Deadline startup_budget;
        startup_budget.cancellation = startup_stop.get_token();
        aa::transport::AoaRecovery startup_recovery;
        startup_recovery.reset_status = log_reset;
        return aa::app::open_wired_link(selector, accessory, store, startup_budget,
                                        &attempted_identity, &startup_recovery);
    }();
    if (!g_running.load()) {
        return 0;
    }
    if (!first_link.has_value()) {
        // ADDITIVE attribution at admission rejection (item 2): the link-error
        // record names the rejected attempt's identity+port. The identity is
        // pseudonymized (trust::redacted_label) and the fields only appear when
        // admission actually refused a captured identity; the existing fields
        // (event/detail/code) are unchanged.
        std::string line = std::string{"{\"event\":\"err\",\"detail\":\"link\",\"code\":\""} +
                          std::string{aa::to_string(first_link.error().code())} + "\"";
        if (!attempted_identity.port_context.empty()) {
            line += ",\"phone_id\":\"" +
                    aa::trust::redacted_label(aa::trust::TransportIdentity{attempted_identity}) +
                    "\",\"port\":\"" +
                    aa::diagnostics::redact_identifier(attempted_identity.port_context) + "\"";
        }
        line += "}";
        log_line(line);
        if (wired_enrolment && bus &&
            first_link.error().code() == aa::ErrorCode::transport_unauthorized_peer &&
            !attempted_identity.port_context.empty() &&
            enrolment.note_refused(attempted_identity).has_value()) {
            // The answer needs no USB. Keep serving the bus until the phone is back.
            auto released = std::async(std::launch::async, [&selector] { release_phone(selector); });
            const int answered = run_wired_enrolment(*bus, enrolment, attempted_identity, deadline);
            while (released.wait_for(std::chrono::seconds{0}) != std::future_status::ready &&
                   bus->cycle(Milliseconds{50})) {
            }
            return answered;
        }
        return 3;
    }
    if (!pinned(first_link.value().phone)) {
        log_line(std::string{kSerialMismatch});
        return 3;
    }
    enrolment.close();  // a session now owns the store; pairing is refused again
    resumable.link_live.store(true);
    std::optional<aa::app::WiredLink> link{std::move(first_link.value())};
    session.attach_transport(link->transport.get());
    if (!bind_link_cipher(link->phone)) {
        // The factory reports why out of band (credential class, cipher
        // configuration); without it every cause looked like a bare null cipher.
        std::string line = "{\"event\":\"err\",\"detail\":\"tls_cipher\"";
        if (const auto reason = aa::transport::last_handshake_cipher_failure(); !reason.empty()) {
            line += ",\"reason\":\"" + reason + "\"";
        }
        line += "}";
        log_line(line);
        return 3;
    }
    if (!session.apply(aa::session::Event::start_discovery).has_value() ||
        !session.phone_discovered(link->phone).has_value() ||
        !session.apply(aa::session::Event::transport_ready).has_value()) {
        log_line("{\"event\":\"err\",\"detail\":\"lifecycle\"}");
        return 1;
    }
    if (!require_video_consumer || managed_screen_gate) {
        if (managed_screen_gate) {
            (void)session.set_screen_visible(false);
        }
        if (!session.send_version_request(1, 6).has_value()) {
            log_line("{\"event\":\"err\",\"detail\":\"version_request\"}");
            return 1;
        }
    }
    log_line("{\"event\":\"ready\",\"state\":\"negotiating\"}");

    aa::tools::ScreenGate screen_gate{managed_screen_gate};
    std::atomic<bool> managed_phone_focus{true};
    std::optional<bool> pending_navigation;
    std::mutex managed_screen_mutex;
    std::uint64_t managed_screen{managed_screen_gate ? 1ULL : 0ULL};
    std::uint64_t managed_screen_open_token{0ULL};
    std::uint64_t reported_paused_screen{managed_screen_gate ? 1ULL : 0ULL};
    aa::tools::ScreenInputQueue input_queue;
    if (managed_screen_gate) input_queue.set_visible(false);
#ifdef AA_WIRED_RECEIVER_SHUTDOWN_TEST
    ObservedSessionMutex session_mutex;
#else
    std::mutex session_mutex;
#endif
    std::atomic<std::int64_t> active_ms{-1};
    std::atomic<bool> session_failed{false};
    std::uint64_t input_unsent{0}; // session thread, then read after its join
    std::atomic<bool> admitted{managed_screen_gate};
    std::mutex gate_mutex;
    std::condition_variable gate_cv;
    const auto drain_video_handoff = [&](Milliseconds first_timeout) {
        if (video_handoff_fd < 0) return;
        std::optional<aa::tools::VideoHandoffEvent> latest;
        Milliseconds wait = first_timeout;
        for (;;) {
            auto event = aa::tools::receive_video_handoff(video_handoff_fd, wait, &managed_location);
            wait = Milliseconds{0};
            if (!event.has_value()) {
                const auto code = event.error().code();
                if (code == aa::ErrorCode::timeout) break;
                // A failed install may already count as delivered in the
                // supervisor. Exit so the next worker gets the current generation.
                if (code == aa::ErrorCode::transport_closed) {
                    // The supervisor closes the handoff before SIGTERM. Publish
                    // shutdown first so the session owner can still say goodbye.
                    if (managed_screen_gate) g_shutdown.store(true);
                } else {
                    session_failed.store(true);
                    log_line_nonblocking(std::string{"{\"event\":\"video_handoff_failed\",\"code\":\""} +
                                         std::string{aa::to_string(code)} + "\"}");
                }
                g_running.store(false);
                break;
            }
            if (event.value().kind == aa::tools::VideoHandoffKind::audio) {
                // Only as the first packet, so before the session thread runs.
                if (!audio_relay.connected()) audio_relay.adopt(std::move(event.value().audio));
                continue;
            }
            if (event.value().kind == aa::tools::VideoHandoffKind::navigation_focus) {
                managed_phone_focus.store(event.value().phone_navigation_focus);
                continue;
            }
            if (event.value().kind == aa::tools::VideoHandoffKind::screen) {
                {
                    std::lock_guard screen_lock(managed_screen_mutex);
                    managed_screen = event.value().screen_generation;
                    managed_screen_open_token = event.value().screen_open_token;
                }
                // A screen-aware worker can negotiate without a video client.
                admitted.store(true);
                gate_cv.notify_all();
                continue;
            }
            if (event.value().kind == aa::tools::VideoHandoffKind::location_clear) continue;
            if (event.value().kind == aa::tools::VideoHandoffKind::location) {
                managed_location.set_provider(event.value().location_provider);
                if (event.value().location) managed_location.update(*event.value().location);
                else managed_location.clear();
                continue;
            }
            if (event.value().kind == aa::tools::VideoHandoffKind::night_mode) {
                managed_night.store(event.value().night ? 1 : 0);
                continue;
            }
            if (event.value().kind == aa::tools::VideoHandoffKind::keyframe) {
                g_forced_keyframe.store(true);
                continue;
            }
            if (event.value().kind == aa::tools::VideoHandoffKind::idr_recovery) {
                managed_idr_strategy.store(static_cast<int>(event.value().idr_recovery));
                continue;
            }
            if (event.value().kind == aa::tools::VideoHandoffKind::insets) {
                const std::lock_guard lock(g_live_insets_mutex);
                g_live_insets = event.value().insets;
                continue;
            }
            latest.emplace(std::move(event.value()));
        }
        if (!latest.has_value() || !g_running.load() ||
            std::chrono::steady_clock::now() >= deadline) {
            return;
        }
        if (latest->kind == aa::tools::VideoHandoffKind::install && latest->producer.has_value()) {
            log_line_nonblocking("{\"event\":\"video_accepted\"}");
            video_outlet.install(std::move(*latest->producer));
            {
                std::lock_guard gate_lock(gate_mutex);
                if (!g_running.load() || std::chrono::steady_clock::now() >= deadline) {
                    return;
                }
                admitted.store(true);
            }
            gate_cv.notify_all();
        } else if (latest->kind == aa::tools::VideoHandoffKind::clear) {
            video_outlet.clear_producer();
        }
    };
    if (video_handoff_fd >= 0) {
        drain_video_handoff(Milliseconds{0});
    }
    if (phone_audio && !audio_relay.connected()) {
        log_line("{\"event\":\"err\",\"detail\":\"audio_relay\"}");
        return 3;
    }
    aa::core::CancellationSource reconnect_stop;
    aa::transport::AoaRecovery recovery;
    recovery.reset_status = log_reset;
    bool runtime_failed = false;

    auto service_control = [&] {
        if (phone_audio && g_running.load() && audio_relay.failure()) {
            const aa::Error error{*audio_relay.failure()};
            session_failed.store(true);
            g_running.store(false);
            (void)session.fail(error);
            log_line_nonblocking("{\"event\":\"err\",\"detail\":\"audio_relay\",\"code\":\"" +
                                 std::string{aa::to_string(error.code())} + "\"}");
            return true;
        }
        if (const auto error = audio_sink ? audio_sink->failure() : std::nullopt) {
            session_failed.store(true);
            g_running.store(false);
            (void)session.fail(*error);
            log_line_nonblocking(audio_failure_event_json(
                "audio_sink_failure", error->code(), audio_sink->failure_context()));
            return true;
        }
        control.checkpoint();
        if (control.revoked()) {
            session_failed.store(true);
            g_running.store(false);
        }
        if (control.finish()) {
            session_failed.store(true);
            g_running.store(false);
            return true;
        }
        return false;
    };

    const auto service_sound = [&] {
        if (audio_sink) return service_audio_completions(session, *audio_sink);
        phone_audio->poll();
        return phone_audio->service(session);
    };
    const auto poll_error = [&](aa::ErrorCode code) {
        return audio_sink ? poll_error_json(code, session, *audio_sink)
                          : poll_error_json(code, session.last_reject(), session.last_queue_rejection());
    };

    aa::ipc::VideoSelectionWatchdog selection_watchdog{};
    bool in_video_recovery = false;
    bool in_receive_poll = false;
    std::optional<aa::protocol::VideoProfile> reported_profile;
    std::optional<aa::protocol::VideoProfile> logged_selection;
    std::string pending_profile_status;
    // Apply now (#221) tokens for the supervisor: insets answers and link resets.
    std::deque<std::string> pending_status;
    std::uint64_t reported_link_epoch = 0;
    std::uint32_t link_resets = 0;  // link_reset tokens sent this session
    bool advertisement_owed = false;  // link_advertised for the current link
    std::atomic<bool> input_endpoint_live{false};
    std::atomic<std::uint64_t> input_retired_epoch{0};
    auto service_video_recovery = [&]() -> bool {
        if (in_video_recovery) {
            return true;
        }
        in_video_recovery = true;
        struct Guard {
            bool &active;
            ~Guard() { active = false; }
        } guard{in_video_recovery};
        std::uint64_t generation = 0;
        std::uint64_t open_token = 0;
        if (bus) {
            generation = bus->service().screen_generation();
            open_token = bus->service().screen_open_token();
        } else {
            std::lock_guard screen_lock(managed_screen_mutex);
            generation = managed_screen;
            open_token = managed_screen_open_token;
        }
        const auto set_input = [&](bool visible) {
            std::vector<aa::ipc::InputEvent> releases;
            const auto dropped =
                input_queue.set_gate(visible, open_token, !visible ? &releases : nullptr);
            if (!visible && !releases.empty()) {
                screen_gate.defer_releases(std::move(releases));
            }
            if (!visible) {
                g_managed_idr.store(false);
                g_forced_keyframe.store(false);
            }
            log_line_nonblocking(std::string{"{\"event\":\"screen_gate\",\"input_dropped\":"} +
                                 std::to_string(dropped) + "}");
        };
        if (auto focus = screen_gate.service(generation, session, video_outlet, set_input); !focus) {
            log_line_nonblocking(poll_error(focus.error().code()));
        }
        const bool input_retired = !managed_screen_gate ||
            (!input_endpoint_live.load(std::memory_order_acquire) &&
             input_retired_epoch.load(std::memory_order_acquire) >= input_queue.snapshot().epoch);
        if (video_handoff_fd >= 0 && (generation % 2 == 1) && generation != reported_paused_screen &&
            screen_gate.closed_at(generation) && !video_outlet.attached() && input_retired) {
            reported_paused_screen = generation;
            pending_status.push_back(aa::tools::screen_paused_status(generation));
        }
        // Held video leaves on time even while the session is mid-send:
        // release_held() needs no session I/O (IDR requests wait for service_pending).
        if (auto held = video_outlet.release_held(); !held) {
            session_failed.store(true);
            g_running.store(false);
            log_line_nonblocking(poll_error(held.error().code()));
            if (!session.failure()) {
                (void)session.fail(held.error());
            }
            return false;
        }
        if (session.outbound_in_progress()) {
            return true;
        }
        if (!video_outlet.idr_dispatching()) {
            if (auto flushed = video_outlet.service_pending(); !flushed) {
                session_failed.store(true);
                g_running.store(false);
                log_line_nonblocking(poll_error(flushed.error().code()));
                if (!session.failure()) {
                    (void)session.fail(flushed.error());
                }
                return false;
            }
        }
        // A new link inside this worker: insets confirmed on the old one are
        // gone (#356 P2-1). Checked before taking a request, so one planned
        // for the old link is refused here instead of reaching the new one
        // (round 5 P2-3). Once the new link's service discovery went out,
        // the supervisor learns which insets it advertised (#361).
        if (session.link_epoch() != reported_link_epoch) {
            if (reported_link_epoch != 0) {
                pending_navigation.reset();
                if (bus) bus->service().report_navigation_request(std::nullopt);
                pending_status.push_back(std::string{aa::tools::kLinkResetToken});
                ++link_resets;
                advertisement_owed = true;
            }
            reported_link_epoch = session.link_epoch();
        }
        if (const auto request = session.take_navigation_request()) {
            if (bus) bus->service().report_navigation_request(request);
            else if (video_handoff_fd >= 0) pending_navigation = request;
        }
        if (advertisement_owed) {
            if (const auto advertised = session.link_advertised_insets()) {
                pending_status.push_back(aa::tools::link_advertised_status({advertised->content, advertised->stable}));
                advertisement_owed = false;
            }
        }
        if (std::optional<aa::tools::VideoHandoffInsets> insets; [&] {
                const std::lock_guard lock(g_live_insets_mutex);
                insets = std::exchange(g_live_insets, std::nullopt);
                return insets.has_value();
            }()) {
            const auto request = aa::tools::from_video_handoff_insets(*insets);
            // The latest target is what a later link advertises (#361), also
            // when this one is refused as stale.
            if (!session.set_discovery_insets(request.id, request.discovery_content, request.discovery_stable)) {
                log_line_nonblocking("{\"event\":\"live_insets\",\"outcome\":\"discovery_refused\"}");
            }
            if (request.discovery_only) {
                // Nothing to send live and no answer (#367).
            } else if (aa::tools::live_insets_for_link(request, link_resets)) {
                session.queue_live_insets(request);
            } else {
                pending_status.push_back(aa::tools::live_insets_status(request.id, false));
                log_line_nonblocking("{\"event\":\"live_insets\",\"outcome\":\"stale_link\"}");
            }
        }
        session.service_content_margins();
        if (const int managed = managed_idr_strategy.exchange(-1); managed >= 0) {
            const auto strategy = static_cast<aa::ipc::IdrRecoveryStrategy>(managed);
            video_outlet.set_idr_strategy(strategy);
            log_line_nonblocking(std::string{"{\"event\":\"idr_recovery_strategy\",\"strategy\":\""} +
                                 std::string{aa::ipc::idr_recovery_strategy_name(strategy)} + "\"}");
        }
        if (sensor_sink.location_requested()) {
            const auto sent = location.with_current([&](const auto& fix) {
                return sensor_sink.poll_location(fix);
            });
            if (!sent) {
                log_line_nonblocking("{\"event\":\"location_send_failed\"}");
            } else if (sent.value()) {
                log_line_nonblocking("{\"event\":\"location_first_batch\"}");
            }
        }
        {
            std::optional<bool> night;
            if (const int managed = managed_night.exchange(-1); managed >= 0) night = managed == 1;
            if (bus) {
                if (const auto chosen = resumable.day_night.take(day_night_seen)) night = chosen;
            }
            if (night) {
                // Sent only once the phone has requested night mode on this
                // link; before that it is stored and answers the request.
                log_line_nonblocking(aa::tools::day_night_event_json(*night, sensor_sink.set_night_mode(*night)));
            }
        }
        while (const auto result = session.take_live_insets_result(std::chrono::steady_clock::now())) {
            pending_status.push_back(aa::tools::live_insets_status(result->id, result->applied));
            log_line_nonblocking(std::string{"{\"event\":\"live_insets\",\"outcome\":\""} +
                                 (result->applied ? "applied" : "not_acknowledged") + "\"}");
        }
        while (!pending_status.empty() && video_handoff_fd >= 0 &&
               aa::tools::send_video_profile_status(video_handoff_fd, pending_status.front())) {
            pending_status.pop_front();
        }
        // Keep a single latest observation under backpressure, ordered after link reset.
        if (pending_navigation && pending_status.empty() &&
            aa::tools::send_video_profile_status(video_handoff_fd, *pending_navigation
                ? aa::tools::kNavigationRequestToken : aa::tools::kNavigationReleaseToken)) {
            pending_navigation.reset();
        }
        if (video_handoff_fd < 0) pending_status.clear();
        if (!video_outlet.idr_dispatching() && g_forced_keyframe.exchange(false)) {
            const auto idr = video_outlet.request_idr_forced("settings_apply");
            if (!idr) {
                log_line_nonblocking(poll_error(idr.error().code()));
                if (idr.error().code() == aa::ErrorCode::channel_focus_restore_failed) {
                    session_failed.store(true);
                    g_running.store(false);
                    if (!session.failure()) (void)session.fail(idr.error());
                    return false;
                }
            }
        }
        if (auto pending = session.service_pending_video_idr(); !pending) {
            if (session.failure()) {
                session_failed.store(true);
                g_running.store(false);
            }
            log_line_nonblocking(poll_error(pending.error().code()));
            if (session.failure()) {
                return false;
            }
        }
        if (!video_outlet.idr_dispatching() &&
            ((bus && bus->service().consume_idr_recovery_request()) ||
             g_managed_idr.exchange(false))) {
            const auto idr = video_outlet.request_idr_external("consumer_ipc");
            if (!idr) {
                const bool fatal = idr.error().code() == aa::ErrorCode::channel_focus_restore_failed;
                if (fatal) {
                    session_failed.store(true);
                    g_running.store(false);
                }
                log_line_nonblocking(poll_error(idr.error().code()));
                if (fatal) {
                    if (!session.failure()) {
                        (void)session.fail(idr.error());
                    }
                    return false;
                }
            }
        }
        const bool session_ready =
            session.state() == aa::session::State::active && session.authenticated();
        const auto selected = session.selected_video_profile();
        const bool has_selection = selected.has_value();
        if (selected != logged_selection) {
            logged_selection = selected;
            if (selected && aa::config::video_profile_downgraded(video_profiles, *selected)) {
                log_line_nonblocking(aa::config::video_profile_downgraded_json(video_profiles.front(), *selected));
            }
        }
        if (video_handoff_fd >= 0 && selected != reported_profile) {
            reported_profile = selected;
            pending_profile_status = selected ? aa::config::video_profile_name(*selected)
                : std::string{aa::tools::kVideoSelectionResetToken};
        }
        if (selection_watchdog.check(session_ready, has_selection,
                                     std::chrono::steady_clock::now())) {
            if (video_handoff_fd >= 0) pending_profile_status = aa::tools::kVideoSelectionTimeoutToken;
            log_line_nonblocking(aa::ipc::video_selection_timeout_json(
                aa::ipc::kVideoSelectionWarningTimeout, video_profiles.size()));
        }
        // After every queued status (#367 round 9): a new link's selection
        // never reaches the supervisor before that link's link_reset.
        if (!pending_profile_status.empty() && pending_status.empty() &&
            aa::tools::send_video_profile_status(video_handoff_fd, pending_profile_status)) {
            pending_profile_status.clear();
        }
        return true;
    };

    const auto sync_navigation = [&] {
        return session.sync_navigation_focus(bus ? bus->service().phone_navigation_focus()
                                                 : managed_phone_focus.load());
    };
    // Only the session owner may write the bounded goodbye. A USB checkpoint
    // can run inside that write, or while another frame is still in flight.
    const auto stop_link = [&] {
        if (managed_screen_gate && g_shutdown.load()) (void)session.send_goodbye();
        session.request_stop();
    };
    auto io_checkpoint = [&] {
        if (session.sending_goodbye()) return;
        if (!g_running.load()) stop_link();
        control.checkpoint();
        if (phone_audio) phone_audio->poll();
        if (in_receive_poll && !session.failure() && g_running.load()) {
            if (!session.outbound_in_progress()) {
                if (auto focus = sync_navigation(); !focus) {
                    session.interrupt_receive(focus.error());
                    return;
                }
            }
            (void)service_video_recovery();
        }
    };

    auto reconnect = [&]() -> aa::core::Result<void> {
        if (service_control()) {
            return aa::Error{aa::ErrorCode::cancelled};
        }
        if (auto lost = session.apply(aa::session::Event::link_lost); !lost) {
            return lost.error();
        }
        // Retire intent before waiting for a replacement. The supervisor's
        // link_reset also advances its video epoch, so keep that on attach.
        pending_navigation.reset();
        if (bus) bus->service().report_navigation_request(std::nullopt);
        bool reset_pending = video_handoff_fd >= 0;
        video_outlet.reset();
        // The new link's phone must ask for night mode again before a live report.
        sensor_sink.link_reset();
        const auto session_budget = session.io_deadline();
        aa::core::CancellationSource open_stop;
        const std::stop_callback cancel_on_session_stop{session_budget.cancellation,
                                                        [&] { open_stop.request_stop(); }};
        const std::stop_callback cancel_on_dispatcher_stop{reconnect_stop.get_token(),
                                                           [&] { open_stop.request_stop(); }};
        auto watch_shutdown = cancel_open_on_shutdown(open_stop);
        const aa::core::Deadline budget{session_budget.until, open_stop.get_token()};
        while (g_running.load()) {
            if (service_control()) {
                return aa::Error{aa::ErrorCode::cancelled};
            }
            if (auto checked = budget.check(); !checked) {
                session.tick();
                return checked.error();
            }
            const aa::core::Deadline slice{
                std::min(budget.until, aa::core::Deadline::Clock::now() + std::chrono::seconds{1}),
                budget.cancellation};
            if (reset_pending) {
                // Retry a full status socket within the existing recovery budget.
                if (!aa::tools::send_video_profile_status(video_handoff_fd, aa::tools::kNavigationResetToken)) {
                    std::this_thread::sleep_for(std::chrono::milliseconds{5});
                    continue;
                }
                reset_pending = false;
            }
            auto relink = aa::app::open_wired_link(selector, accessory, store, slice,
                                                  nullptr, &recovery);
            if (!g_running.load() || service_control()) {
                return aa::Error{aa::ErrorCode::cancelled};
            }
            if (relink) {
                if (!pinned(relink.value().phone)) {
                    log_line_nonblocking(std::string{kSerialMismatch});
                    return aa::Error{aa::ErrorCode::transport_unauthorized_peer};
                }
                if (relink.value().phone.key != link->phone.key) {
                    return aa::Error{aa::ErrorCode::transport_unauthorized_peer};
                }
                link.emplace(std::move(relink.value()));
                control.bind_phone(link->phone);
                link->transport->set_io_checkpoint(io_checkpoint);
                session.attach_transport(link->transport.get());
                input_queue.reset_link();
                screen_gate.clear_pending_releases();
                if (!bind_link_cipher(link->phone)) {
                    return aa::Error{aa::ErrorCode::transport_unauthorized_peer};
                }
                if (auto connected = session.apply(aa::session::Event::reconnect); !connected) {
                    return connected.error();
                }
                if (auto ready = session.apply(aa::session::Event::transport_ready); !ready) {
                    return ready.error();
                }
                const auto sent = session.send_version_request(1, 6);
                if (sent) {
                    // The new link's first night-mode report (#221).
                    log_line_nonblocking(aa::tools::day_night_session_start_json(sensor_sink.night_mode()));
                    return {};
                }
                return sent.error();
            } else if (relink.error().code() != aa::ErrorCode::transport_unavailable &&
                       relink.error().code() != aa::ErrorCode::timeout &&
                       relink.error().code() != aa::ErrorCode::transport_closed &&
                       relink.error().code() != aa::ErrorCode::transport_io) {
                return relink.error();
            }
            std::mutex mutex;
            std::condition_variable_any cv;
            std::unique_lock lock(mutex);
            cv.wait_until(lock, budget.cancellation,
                          std::min(budget.until, std::chrono::steady_clock::now() +
                                                    std::chrono::milliseconds{50}),
                          [] { return false; });
            lock.unlock();
            if (service_control()) {
                return aa::Error{aa::ErrorCode::cancelled};
            }
        }
        return aa::Error{aa::ErrorCode::cancelled};
    };

    // A request the main thread received while the link was down reaches
    // the next link's service discovery (#367): peek at it there, and leave
    // it for service_video_recovery to answer.
    session.set_before_discovery([&session] {
        std::optional<aa::tools::VideoHandoffInsets> insets;
        {
            const std::lock_guard lock(g_live_insets_mutex);
            insets = g_live_insets;
        }
        if (!insets) return;
        const auto request = aa::tools::from_video_handoff_insets(*insets);
        (void)session.set_discovery_insets(request.id, request.discovery_content, request.discovery_stable);
    });
    std::thread session_thread([&] {
        control.bind_owner();
        control.bind_phone(link->phone);
        link->transport->set_io_checkpoint(io_checkpoint);
        if (require_video_consumer && !managed_screen_gate) {
            while (!admitted.load() && g_running.load()) {
                {
                    std::lock_guard lock(session_mutex);
                    if (service_control()) {
                        break;
                    }
                    session.tick();
                    if (session.failure()) {
#ifdef AA_WIRED_RECEIVER_SHUTDOWN_TEST
                        if (required_failure_observation) {
                            required_failure_observation->negotiation_timeout =
                                session.failure()->code() == aa::ErrorCode::timeout;
                        }
#endif
                        session_failed.store(true);
                        g_running.store(false);
                        break;
                    }
                    if (std::chrono::steady_clock::now() >= deadline) {
                        g_running.store(false);
                        break;
                    }
                }
                std::unique_lock gate_lock(gate_mutex);
                gate_cv.wait_until(gate_lock, std::min(deadline, std::chrono::steady_clock::now() +
                                                     std::chrono::milliseconds{50}), [&] {
                    return admitted.load() || !g_running.load();
                });
            }
            if (admitted.load() && g_running.load()) {
#ifdef AA_WIRED_RECEIVER_SHUTDOWN_TEST
                if (deadline_observation) {
                    deadline_observation->cross(DeadlineObservation::Edge::owner);
                }
#endif
                const std::lock_guard lock(session_mutex);
                if (!g_running.load() || std::chrono::steady_clock::now() >= deadline) {
                    g_running.store(false);
                } else if (!session.send_version_request(1, 6).has_value()) {
                    session_failed.store(true);
                    g_running.store(false);
                    log_line_nonblocking("{\"event\":\"err\",\"detail\":\"version_request\"}");
                }
#ifdef AA_WIRED_RECEIVER_SHUTDOWN_TEST
                if (deadline_observation) {
                    deadline_observation->finish_owner();
                }
#endif
            }
        }
        while (g_running.load()) {
            aa::core::Result<void> audio_service{};
            {
                std::lock_guard lock(session_mutex);
                audio_service = service_sound();
                if (service_control()) {
                    break;
                }
                session.tick();
                if (audio_service) {
                    audio_service = service_sound();
                }
                if (session.failure()) {
                    session_failed.store(true);
                    g_running.store(false);
                    break;
                }
                if (!service_video_recovery()) {
                    break;
                }
                while (auto event = input_queue.pop()) {
                    if (managed_screen_gate && !screen_gate.visible()) {
                        ++input_unsent;
                        break;
                    }
                    const auto outcome = session.submit_input(*event);
                    if (!outcome) ++input_unsent;
                    const bool ui_command = test_live_ui_config && aa::ipc::test_video_ui_command(*event);
                    if (ui_command) {
                        if (!outcome) {
                            log_line_nonblocking(
                                std::string{"{\"event\":\"live_ui_config\",\"outcome\":\"send_failed\",\"code\":\""}
                                + std::string{aa::to_string(outcome.error().code())} + "\"}");
                        }
                    }
                    if (service_control()) {
                        break;
                    }
                    if (ui_command) { continue; }
                    log_runtime(std::string{"{\"event\":\"input_forwarded\",\"ok\":\""} +
                                (outcome.has_value() ? "true" : "false") + "\"}");
                }
            }
            if (!g_running.load()) {
                break;
            }
            auto polled = [&]() -> aa::core::Result<bool> {
                if (!audio_service) return audio_service.error();
                if (auto focus = sync_navigation(); !focus) return focus.error();
                in_receive_poll = true;
                auto result = audio_sink ? receive_with_audio(session, *audio_sink, &video_outlet)
                                         : receive_with_relay(session, *phone_audio, video_outlet);
                in_receive_poll = false;
                return result;
            }();
            {
                std::lock_guard lock(session_mutex);
                if (service_control()) {
                    break;
                }
                if (session.failure()) {
                    session_failed.store(true);
                    g_running.store(false);
                    break;
                }
                if (polled) {
                    if (auto serviced = service_sound(); !serviced) {
                        polled = serviced.error();
                    }
                }
                if (session.state() == aa::session::State::stopping) {
                    g_running.store(false);
                    break;
                }
                if (!polled.has_value()) {
                    const auto code = polled.error().code();
                    if (!g_running.load()) {
                        break;
                    }
                    log_line_nonblocking(poll_error(code));
                    // A managed worker owns one StartSession. It cannot see
                    // a new supervisor barrier while reopening USB on its own.
                    if (!managed_screen_gate && !session.failure() &&
                        (code == aa::ErrorCode::transport_closed ||
                         code == aa::ErrorCode::transport_io || code == aa::ErrorCode::timeout ||
                         code == aa::ErrorCode::transport_peer_silent)) {
                        const auto recovered = reconnect();
                        if (recovered) {
                            continue;
                        }
                        if (!g_running.load()) {
                            break;
                        }
                        session_failed.store(true);
                        g_running.store(false);
                        (void)session.fail(recovered.error());
                    } else if (!session.failure()) {
                        session_failed.store(true);
                        g_running.store(false);
                        (void)session.fail(polled.error());
                    }
                    session_failed.store(true);
                    g_running.store(false);
                    break;
                }
                if (session.state() == aa::session::State::negotiating &&
                    session.channel_opens() > 0) {
                    if (session.apply(aa::session::Event::negotiation_succeeded)) {
                        recovery.resets = 0;
                    }
                }
                if (session.state() == aa::session::State::active && active_ms.load() < 0) {
                    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                                             std::chrono::steady_clock::now() - started)
                                             .count();
                    active_ms.store(elapsed);
                    log_line_nonblocking("{\"event\":\"active\",\"startup_ms\":" +
                                         std::to_string(elapsed) + "}");
                }
                if (!service_video_recovery()) {
                    break;
                }
            }
        }
        // Bounded wait for an in-flight ForgetPhone write, never under the
        // session mutex (the input thread and video recovery take it).
        control.drain_persistence();
        std::lock_guard lock(session_mutex);
        if (audio_sink) audio_sink->stop();
        if (phone_audio) {
            phone_audio->end();
            log_line_nonblocking(audio_relay.turnaround_json());
        }
        (void)control.finish();
        stop_link();
        session.tick();
        if (session.state() == aa::session::State::stopping) {
            (void)session.apply(aa::session::Event::cleanup_finished);
#ifdef AA_WIRED_RECEIVER_SHUTDOWN_TEST
            if (shutdown_observation) {
                shutdown_observation->reset_finished(
                    session.state() == aa::session::State::disconnected);
            }
#endif
        }
        link->transport->set_io_checkpoint({});
        control.close();
    });

    std::thread input_thread([&] {
        while (g_running.load()) {
            if (managed_screen_gate) {
                aa::tools::run_managed_wired_input_iteration(
                    input_server.value(), input_queue, g_running, input_endpoint_live,
                    input_retired_epoch,
                    [] { log_line_nonblocking("{\"event\":\"input_accepted\"}"); });
                continue;
            }
            auto endpoint = input_server.value().accept_sender(Milliseconds{200});
            if (!endpoint) {
                continue;
            }
            log_line_nonblocking("{\"event\":\"input_accepted\"}");
            while (g_running.load()) {
                auto event = endpoint.value().receive(Milliseconds{200});
                if (!event) {
                    if (event.error().code() == aa::ErrorCode::timeout) {
                        continue;
                    }
                    input_queue.release_held();
                    break;
                }
                input_queue.push(event.value());
            }
            endpoint.value().close();
        }
    });

    const auto runtime_slice = [&] {
        return Milliseconds{std::max<std::int64_t>(0, std::min<std::int64_t>(200,
            std::chrono::ceil<std::chrono::milliseconds>(
                deadline - std::chrono::steady_clock::now()).count()))};
    };
    // A started projection that stops for any reason (StopProjection,
    // UnregisterConsumer, owner loss) ends this session (#240 review P3-4).
    bool projection_started = false;
    while (g_running.load() && std::chrono::steady_clock::now() < deadline) {
        if (video_handoff_fd >= 0) {
            drain_video_handoff(runtime_slice());
            continue;
        }
        if (bus) {
            auto step = bus->cycle(runtime_slice());
            if (!step.has_value()) {
                runtime_failed = true;
                break;
            }
            const auto control_state = bus->service().state();
            if (control_state.projection == aa::ipc::ProjectionState::projecting) {
                projection_started = true;
                if (require_video_consumer && bus->service().screen_generation() && !admitted.exchange(true)) {
                    gate_cv.notify_all();
                }
            } else if (projection_started && resumable.stop_session()) {
                break;
            }
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds{runtime_slice().count});
        }
#ifdef AA_WIRED_RECEIVER_SHUTDOWN_TEST
        if (deadline_observation) {
            deadline_observation->cross(DeadlineObservation::Edge::dispatch);
        }
#endif
        if (!g_running.load() || std::chrono::steady_clock::now() >= deadline) {
            break;
        }
        const auto accept_timeout = (require_video_consumer && !admitted.load())
                                        ? runtime_slice()
                                        : Milliseconds{0};
        auto producer = video.value().accept_consumer(accept_timeout);
        if (producer.has_value()) {
#ifdef AA_WIRED_RECEIVER_SHUTDOWN_TEST
            if (deadline_observation) {
                deadline_observation->cross(DeadlineObservation::Edge::accepted);
            }
#endif
            if (!g_running.load() || std::chrono::steady_clock::now() >= deadline) {
                break;
            }
            log_line_nonblocking("{\"event\":\"video_accepted\"}");
            video_outlet.install(std::move(producer.value()));
            {
                std::lock_guard gate_lock(gate_mutex);
                if (!g_running.load() || std::chrono::steady_clock::now() >= deadline) {
                    break;
                }
                admitted.store(true);
            }
            gate_cv.notify_all();
#ifdef AA_WIRED_RECEIVER_SHUTDOWN_TEST
            if (deadline_observation) {
                deadline_observation->hold_dispatcher();
            }
#endif
        }
    }

    g_running.store(false);
    // A link open can wait for re-enumeration while the owner holds the mutex.
    // Wake it before taking the mutex for the ordered session stop.
    reconnect_stop.request_stop();
#ifdef AA_WIRED_RECEIVER_SHUTDOWN_TEST
    if (shutdown_observation) {
        shutdown_observation->published_false();
    }
#endif
    {
        const std::lock_guard lock(session_mutex);
#ifdef AA_WIRED_RECEIVER_SHUTDOWN_TEST
        if (shutdown_observation) {
            shutdown_observation->main_stop();
        }
#endif
        if (!managed_screen_gate) session.request_stop();
    }
#ifdef AA_WIRED_RECEIVER_SHUTDOWN_TEST
    if (shutdown_observation) {
        shutdown_observation->main_join();
    }
#endif
    session_thread.join();
    if (bus) bus->service().report_navigation_request(std::nullopt);
    input_thread.join();

    if (auto finished = audio_sink ? audio_sink->finish() : aa::core::Result<void>{}; !finished) {
        log_line_nonblocking(audio_failure_event_json("audio_finish", finished.error().code(), audio_sink->failure_context()));
        runtime_failed = true;
    }

    video_outlet.close();
    input_server.value().close();
    if (video.has_value()) {
        video.value().close();
    }

    const auto total = std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::steady_clock::now() - started)
                           .count();
    log_line("{\"event\":\"stopping\",\"duration_ms\":" + std::to_string(total) +
             ",\"startup_ms\":" + std::to_string(active_ms.load()) +
             ",\"input_sends\":" + std::to_string(session.input_sends()) +
             ",\"input_failures\":" + std::to_string(session.input_send_failures()) +
             ",\"channel_opens\":" + std::to_string(session.channel_opens()) +
             ",\"version_responses\":" + std::to_string(session.version_responses()) +
             ",\"unhandled_controls\":" + std::to_string(session.unhandled_controls()) +
             ",\"input_dropped\":" + std::to_string(input_queue.dropped()) +
             // Compare with the silence limit; -1 means no ping was answered (#504).
             ",\"slowest_ping_ms\":" + std::to_string(session.slowest_ping().value_or(std::chrono::milliseconds{-1}).count()) + "}");
    if (audio_sink) recorded_run.totals.add_sound(audio_sink->final_account());
    recorded_run.totals.pictures_dropped = video_outlet.dropped();
    // With what was still queued.
    recorded_run.totals.input_dropped = input_queue.set_visible(false) + input_unsent;
    if (const auto *writer = aa::wired_receiver::active_stdout_log.load();
        writer && writer->latched_error()) {
        runtime_failed = true;
    }
    return runtime_failed || session_failed.load() ? 1 : 0;
}
enum class ResumeArm { start, shutdown, log_failed };
// Re-arms g_running for a resumed session. A stop that landed after the wait's
// last check must still win over this store: a signal (g_shutdown), or a
// stdout-log failure, which latches its error before it clears g_running, so
// reading the latch after the store sees every failure the store overwrote.
ResumeArm arm_resumed_session(const aa::wired_receiver::StdoutLog *writer) {
    g_running.store(true);
    if (g_shutdown.load()) return ResumeArm::shutdown;
    if (writer && writer->latched_error()) {
        g_running.store(false);
        return ResumeArm::log_failed;
    }
    return ResumeArm::start;
}
int receiver_main(int argc, char **argv) {
    ResumableControl resumable;
    const auto close_bus = [&] {
        if (resumable.bus) resumable.bus->close();
    };
    for (;;) {
        resumable.consumer_stopped = false;
        const int code = receiver_session(argc, argv, resumable);
        const auto *writer = aa::wired_receiver::active_stdout_log.load();
        const bool resume = code == 0 && resumable.bus && resumable.consumer_stopped &&
                            !g_shutdown.load() && !(writer && writer->latched_error()) &&
                            resumable.deadline &&
                            std::chrono::steady_clock::now() < *resumable.deadline;
        if (!resume) {
            close_bus();
            return code;
        }
        // The consumer stopped projection: keep the bus and its registration,
        // and open a fresh session on the next StartProjection.
        log_line("{\"event\":\"ready\",\"state\":\"waiting_for_start\"}");
        bool start = false;
        while (!g_shutdown.load() && std::chrono::steady_clock::now() < *resumable.deadline) {
            const auto slice = std::max<std::int64_t>(0, std::min<std::int64_t>(200,
                std::chrono::ceil<std::chrono::milliseconds>(
                    *resumable.deadline - std::chrono::steady_clock::now()).count()));
            if (auto step = resumable.bus->cycle(Milliseconds{slice}); !step.has_value()) {
                log_line("{\"event\":\"err\",\"detail\":\"dbus\"}");
                close_bus();
                return 1;
            }
            if (writer && writer->latched_error()) break;
            const auto control_state = resumable.bus->service().state();
            if (control_state.consumer.value &&
                control_state.projection == aa::ipc::ProjectionState::projecting) {
                start = true;
                break;
            }
        }
        if (!start) {
            close_bus();
            return writer && writer->latched_error() ? 1 : 0;
        }
        switch (arm_resumed_session(writer)) {
        case ResumeArm::start: break;
        case ResumeArm::shutdown: close_bus(); return 0;
        case ResumeArm::log_failed: close_bus(); return 1;
        }
    }
}
} // namespace

int main(int argc, char **argv) {
#ifdef AA_MANAGED_QA
    if (!aa::qa::start(argc, argv)) return 2;
#else
    if (!aa::config::standalone_start(argc, argv, "AA-mode-v1:wired")) return 2;
#endif
    // Before any GStreamer/NVIDIA load: JSON moves to a private descriptor and
    // fd 1 becomes /dev/null (tools/json_stdout.hpp).
    aa::tools::StdoutIsolation isolation;
    if (!isolation.ok()) {
        isolation.report_failure("aa-wired-receiver");
#ifdef AA_WIRED_RECEIVER_SHUTDOWN_TEST
        return aa::tools::kStdoutIsolationFailed;
#else
        aa::tools::StdoutIsolation::end_process(aa::tools::kStdoutIsolationFailed);
#endif
    }
    int code = 0;
    {
        aa::wired_receiver::StdoutLogScope logging{g_running};
        code = receiver_main(argc, argv);
        const auto error = logging.log.finish();
        code = code != 0 ? code : (error ? 1 : 0);
    }
#ifdef AA_WIRED_RECEIVER_SHUTDOWN_TEST
    return isolation.release(code);
#else
    aa::tools::StdoutIsolation::end_process(code);
#endif
}
