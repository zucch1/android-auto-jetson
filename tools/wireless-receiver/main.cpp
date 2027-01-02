// SPDX-License-Identifier: GPL-3.0-or-later
#include <aa/config/InstallationMode.hpp>
#ifdef AA_MANAGED_QA
#include "../managed-qa/Admission.hpp"
#endif
#include "IdrGate.hpp"
#include "Options.hpp"
#include "Runtime.hpp"
#include "AudioBaseline.hpp"
#include "ScreenBaseline.hpp"
#include "Supervisor.hpp"
#include "WiredWorker.hpp"
#include "WorkerStatus.hpp"
#include "WirelessStartup.hpp"
#include "../audio_relay.hpp"
#include "../day_night_event.hpp"
#include "../screen_description.hpp"
#include <aa/app/WiredEnrolment.hpp>
#include <aa/ipc/DayNightSettings.hpp>
#include <aa/ipc/DisplaySettings.hpp>
#include <aa/ipc/LiveApply.hpp>
#include <aa/ipc/RuntimeSettings.hpp>
#include <aa/tls/Credentials.hpp>
#include <aa/trust/PairingPolicy.hpp>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <optional>
#include <string>
#include <system_error>
#include <thread>
#include <unistd.h>
#include <utility>
#include <variant>
#include <vector>

namespace aa::wireless_receiver {

int run_wireless_projection(const Options& options, app::WirelessReceiver& receiver,
                            helper::BusClient& helper, ipc::ControlBusService& bus,
                            const std::optional<trust::TransportIdentity>& identity,
                            Runtime::Clock::time_point deadline, ipc::VideoServer& video,
                            ipc::InputServer& input, tools::RunTotals& totals,
                            WirelessKeep keep_running = {},
                            ManagedVideoBroker* managed_video = nullptr,
                            WirelessAudioLifecycle* audio_lifecycle = nullptr, ManagedWifi* wifi = nullptr,
                            ManagedBluetooth* bluetooth = nullptr,
                            tools::ManagedAudio* managed_audio = nullptr) {
    WirelessAudioLifecycle local_lifecycle;
    auto& lifecycle = audio_lifecycle != nullptr ? *audio_lifecycle : local_lifecycle;
    WirelessAudioStartupResult startup;
    std::optional<RetireAudioAtEnd> retire_audio;
    if (!managed_audio) { // else infotainment plays, and AA opens no sound output
        startup = start_wireless_audio_ready(
            lifecycle,
            [&options] {
                return std::make_unique<aa::audio::AudioRenderWorker>(
                    audio_config(options.audio_backend,
                                 aa::core::Nanoseconds{options.audio_catch_up_watermark_ms * 1'000'000LL},
                                 aa::core::Nanoseconds{options.audio_playout_ms * 1'000'000LL},
                                 options.adaptive_audio),
                    audio_telemetry(options.diagnostic_timing),
                    aa::audio::AudioRouter::open,
                    aa::audio::AudioRenderWorker::monotonic_now,
                    aa::audio::AudioRenderWorker::kDefaultAckReleaseDrainTimeout,
                    aa::audio::AudioCreditPolicy{options.audio_max_unacked});
            },
            [&bus](core::Milliseconds wait) -> core::Result<void> {
                if (auto step = bus.cycle(wait); !step) return step.error();
                return {};
            },
            [&bus] { return bus.service().state(); },
            video, managed_video, keep_running, deadline, running);
        if (startup.bus_error) {
            report("session bus dispatch", startup.bus_error->code());
            running.store(false);
            return 1;
        }
        if (startup.stopped || !startup.opened) return 0;
        if (!startup.worker) {
            // The sound output did not open within the limit. Fail this start; the
            // next one waits, again with a limit, for the stuck open to return.
            report("audio output open", startup.opened->error().code());
            log_line(aa::audio::audio_failure_event_json("audio_open", startup.opened->error().code(), {}));
            return 3;
        }
        retire_audio.emplace(lifecycle, startup.worker);
        auto& audio_sink = *startup.worker;
        const auto& opened = *startup.opened;
        if (const auto report_sink = audio_sink.sink_report();
            opened || !report_sink.cause.empty() || !report_sink.candidates.empty()) {
            aa::audio::log_sink_selected(report_sink, "open", audio_telemetry());
        }
        if (!opened) {
            report("audio router", opened.error().code());
            log_line(aa::audio::audio_failure_event_json("audio_router", opened.error().code(),
                                                         audio_sink.failure_context()));
            return 3;
        }
    }
    // Runtime settings (#221, 1.11.0, packaged supervisor): the consumer's
    // values replace the operator flags for this projection. The non-live
    // ones are read here, once per projection.
    auto* runtime_settings = bus.service().runtime_settings_policy();
    constexpr auto kWireless = ipc::RuntimeSettings::Transport::wireless;
    const std::uint32_t video_max_unacked =
        runtime_settings ? runtime_settings->video_max_unacked() : options.video_max_unacked;
    const auto idr_recovery = runtime_settings ? runtime_settings->idr_recovery(kWireless) : options.idr_recovery;
    std::uint64_t runtime_settings_seen = 0;
    if (runtime_settings) {
        runtime_settings_seen = runtime_settings->generation();
        runtime_settings->begin_session(kWireless);
    }
    struct EndRuntimeSession {
        ipc::RuntimeSettings* settings;
        ~EndRuntimeSession() {
            if (settings) settings->end_session();
        }
    } end_runtime_session{runtime_settings};
    Media media = managed_audio ? Media{*managed_audio, video_max_unacked, options.diagnostic_timing}
                                : Media{*startup.worker, video_max_unacked, options.diagnostic_timing};
    media.sensors.set_driving_limits(options.driving_limits);  // Runtime::run() applies the saved choice
    aa::tools::PlayoutOptions playout_options{
        options.audio_playout_ms, options.audio_catch_up_watermark_ms,
        runtime_settings ? runtime_settings->video_delay_ms(kWireless) : options.video_delay_ms,
        runtime_settings ? runtime_settings->video_pacing(kWireless) : options.video_pacing};
    std::chrono::milliseconds video_hold{};
    bool follow = false;
    if (managed_audio) {
        video_hold = aa::tools::configure_idle_hold(media.video, playout_options);
    } else {
        aa::tools::configure_video_hold(media.video, *startup.worker, playout_options, follow, video_hold);
    }
    // Held frames leave at their due on the outlet's own timer, not only
    // when the owner thread next reaches a checkpoint (window 14).
    if (follow || video_hold.count() > 0) {
        try {
            media.video.start_release_timer();
        } catch (const std::system_error &) {
            // Thread creation failed (EAGAIN under thread or memory limits).
            report("video release timer", ErrorCode::internal);
            log_line("{\"event\":\"video_release_timer_error\",\"reason\":\"start_failed\"}");
            return 3;
        }
    }
    // video_delay_ms is always a number: the fixed hold, or the hold used
    // until the first playout write when video_hold is "match".
    log_line(aa::tools::media_policy_json("wireless_media_policy", playout_options,
                                          managed_audio ? audio::kWirelessCreditWindow : options.audio_max_unacked,
                                          follow, video_hold, video_max_unacked));
    // Receiver precedes ControlService so its confirmation observer is valid
    // throughout bus dispatch and the bus's final owner teardown.
    auto link_config = media.config(options.video_profiles);
    link_config.session.content_margins = bus.service().content_margins();
    // The receiver logs the description it advertised (numbers only, #221).
    link_config.session.on_screen_advertised = [](const config::Screen& screen) {
        log_line_nonblocking(tools::screen_description_event(screen));
    };
    auto offered_profiles = options.video_profiles;
    auto* settings = bus.service().video_policy();
    auto* display = bus.service().display_policy();
    if (settings) {
        link_config.video_offer = [&, display] {
            if (bus.service().state().projection != ipc::ProjectionState::projecting) {
                return std::vector<protocol::VideoProfile>{};
            }
            auto profiles = settings->begin_phone(bus.service().viewport());
            if (display) display->begin_phone(bus.service().viewport());
            offered_profiles = profiles;
            return profiles;
        };
    }
    link_config.ap_channel = options.ap_channel;
    receiver.configure(std::move(link_config));
    struct ClearLinkConfig {
        app::WirelessReceiver& receiver;
        ipc::VideoSettings* settings;
        ~ClearLinkConfig() {
            receiver.configure({});
            if (settings) settings->end_phone();
        }
    } clear_link_config{receiver, settings};
    media.send = [&receiver](aa::protocol::ChannelRole role, std::vector<std::byte> payload) {
        auto *session = receiver.session();
        return session ? session->send_channel_payload(role, std::move(payload))
                       : aa::core::Result<void>{aa::Error{aa::ErrorCode::transport_closed}};
    };
    media.video.set_idr_recovery({
        [&receiver] {
            auto *session = receiver.session();
            return session && session->video_projecting();
        },
        [&receiver] {
            auto *session = receiver.session();
            return session ? session->request_video_idr()
                           : aa::core::Result<void>{aa::Error{aa::ErrorCode::transport_closed}};
        },
        {},
        [&receiver](bool focus_transition) {
            auto *session = receiver.session();
            return session ? session->request_video_idr(focus_transition)
                           : aa::core::Result<void>{aa::Error{aa::ErrorCode::transport_closed}};
        },
        idr_recovery,
    });
    Runtime runtime{receiver, helper, bus, video, input,
                    media, identity, deadline};
    runtime.totals = &totals;
    runtime.runtime_settings_seen = runtime_settings_seen;
    runtime.keep_running = std::move(keep_running);
    runtime.managed_video = managed_video;
    runtime.wifi = wifi;
    runtime.bluetooth = bluetooth;
    runtime.offered_video_profiles = &offered_profiles;
    log_line("{\"event\":\"ready\",\"state\":\"waiting_for_consumer\"}");
    return runtime.run();
}

// Review of #351: a session start whose screen would leave a pane below the
// floor is refused. Log it (numbers only) and tell the consumer, which also
// reads reason=offer_refused from GetContentMarginsStatus. Cleared before the
// bus goes away.
struct RefusalReporter final {
    config::ContentMargins& margins;
    RefusalReporter(config::ContentMargins& watched, ipc::ControlBusService& bus) : margins(watched) {
        margins.set_refusal_observer([&bus] {
            log_line_nonblocking("{\"event\":\"screen_offer_refused\",\"reason\":\"pane\"}");
            bus.service().emit_diagnostic(ipc::DiagnosticSeverity::warning, "screen_offer_refused",
                                          bus.service().registered_consumer().value);
        });
    }
    RefusalReporter(const RefusalReporter&) = delete;
    RefusalReporter& operator=(const RefusalReporter&) = delete;
    ~RefusalReporter() { margins.set_refusal_observer({}); }
};

core::Result<void> check_projection_credentials() {
    try {
        (void)tls::load_credentials();
        return {};
    } catch (const tls::Error& error) {
        std::fprintf(stderr, "aa-wireless-receiver: %s\n", error.what());
        return Error{ErrorCode::session_illegal_transition};
    }
}

struct ProjectionSockets final {
    ipc::VideoServer video;
    ipc::InputServer input;
    // The generation last queued for the wired worker. A receive failure
    // exits the worker, and its replacement gets the current generation.
    std::uint64_t wired_video_generation{0};

    static core::Result<ProjectionSockets> listen(const Options& options,
                                                  bool managed = false) {
        auto video = ipc::VideoServer::listen(
            {options.video_socket}, {{}, ipc::current_uid(), managed});
        if (!video) return video.error();
        auto input = ipc::InputServer::listen({options.input_socket}, {ipc::current_uid()});
        if (!input) return input.error();
        return ProjectionSockets{std::move(video.value()), std::move(input.value())};
    }
};

int run_managed(const Options& options, trust::ApprovedPhoneStore& store, helper::BusClient& helper,
                app::WirelessReceiver& receiver, ipc::PairingIdSource& ids, trust::PairingPolicy& phones,
                Runtime::Clock::time_point deadline, DiagnosticOutput& diagnostic_output,
                const ipc::ResourceModePolicy& mode_policy, tools::RunTotals& totals) {
    WirelessAudioLifecycle wireless_audio;
    // Attachment numbers and pending screen retirement span selections,
    // even though each managed selection gets fresh listeners.
    ScreenBaseline screen_baseline;
    ManagedVideoBroker video_broker;
    std::optional<ProjectionSockets> sockets;
    ipc::ControlBusService* bus_ptr = nullptr;
    ipc::VideoSettings video_settings{options.store_dir / "video-settings",
                                     options.video_profiles, options.operator_video_profiles};
    if (auto loaded = video_settings.load(); !loaded) {
        report("video settings load", loaded.error().code());
    }
    ipc::ProjectionPolicy policy{};
    policy.video = &video_settings;
    // Before the first poll, so no consumer is ever accepted unserialized.
    video_broker.set_serialized(mode_policy.mode == ipc::ResourceMode::managed);
    video_broker.set_error_reporter([&bus_ptr](const char* what, ErrorCode code) {
        report(what, code);
        log_line_nonblocking(
            "{\"event\":\"video_consumer_setup_failed\",\"operation\":\"" +
            std::string{what} + "\",\"error\":\"" + std::string{to_string(code)} + "\"}");
        if (bus_ptr != nullptr) {
            bus_ptr->service().emit_diagnostic(
                ipc::DiagnosticSeverity::error, "video_consumer_setup_failed",
                bus_ptr->service().registered_consumer().value);
        }
    });
    policy.check_ready = [&]() -> core::Result<void> {
        if (auto credentials = check_projection_credentials(); !credentials) return credentials.error();
        // A quick pairing_only -> projection_ready toggle can arrive before the
        // loop has released the listeners: keep the ones already open.
        if (sockets) return {};
        auto opened = ProjectionSockets::listen(options, /*managed=*/true);
        if (!opened) {
            report("projection sockets", opened.error().code());
            return Error{ErrorCode::session_illegal_transition};
        }
        sockets.emplace(std::move(opened.value()));
        return {};
    };
    policy.before_start_projection = [&]() -> core::Result<void> {
        if (!sockets) return {};
        auto released = video_broker.release_connection(&sockets->video);
        sockets->wired_video_generation = video_broker.generation();
        if (!released) {
            report("video listener drain", released.error().code());
            return released.error();
        }
        return {};
    };
    const auto offers = video_settings.margin_offers();
    if (const auto refusal = invalid_operator_screen(options, offers); !refusal.empty()) {
        std::fputs(refusal.c_str(), stderr);
        return 2;
    }
    config::ContentMargins margins{options.screen, offers};
    // The consumer's display description (#221 phase 4) replaces operator
    // fields one by one; the operator flags stay the defaults.
    ipc::DisplaySettings display{options.store_dir / "display-description", options.screen,
                                 options.screen_experimental_geometry, margins};
    if (auto loaded = display.load(); !loaded) {
        report("display description load", loaded.error().code());
    }
    policy.display = &display;
    // The consumer's day/night choice (#221, 1.9.0): the night-mode sensor
    // value, live in the running session and saved for the next start.
    ipc::DayNightSettings day_night{options.store_dir / "day-night"};
    if (auto loaded = day_night.load(); !loaded) {
        report("day/night load", loaded.error().code());
    }
    std::uint64_t wired_day_night{};
    bool wired_provider{};
    std::int64_t wired_fix_time{};
    // Runtime settings (#221, 1.11.0): the operator flags are the defaults;
    // the consumer's choices persist in runtime-settings. The wired worker
    // gets none of the supervisor's media flags, so its defaults are its own.
    ipc::RuntimeSettings runtime_settings{
        ipc::RuntimeSettings::Defaults{
            .wireless_diagnostics = options.diagnostics,
            .wireless_idr_recovery = options.idr_recovery,
            .wireless_video_pacing = options.video_pacing,
            .wireless_video_delay_ms = options.video_delay_ms,
            .wireless_video_max_unacked = options.video_max_unacked,
            .wireless_audio_playout_ms = options.audio_playout_ms,
            .wired_idr_recovery = ipc::IdrRecoveryStrategy::auto_escalate,
            .wired_video_pacing = false,
            .wired_video_delay_ms = std::nullopt,
            .wired_audio_playout_ms = audio::kWiredPlayoutDepth.count / 1'000'000,
            .driving_limits = options.driving_limits,
        },
        options.store_dir / "runtime-settings"};
    if (auto loaded = runtime_settings.load(); !loaded) {
        report("runtime settings load", loaded.error().code());
    }
    // wireless.diagnostics is live in this process.
    const auto log_runtime_settings = [&] {
        std::string line{"{\"event\":\"runtime_settings\""};
        for (const auto& row : runtime_settings.rows()) {
            line += ",\"" + row.at("name") + "\":\"" + row.at("value") + "\"";
        }
        log_line_nonblocking(line + "}");
    };
    diagnostic_output.set_enabled(runtime_settings.diagnostics());
    runtime_settings.set_observer([&] {
        diagnostic_output.set_enabled(runtime_settings.diagnostics());
        log_runtime_settings();
    });
    policy.runtime = &runtime_settings;
    // After the bus is gone, on every way out: finish the saves a slow disk held
    // up, and report any that failed (#392).
    struct FinishSaves {
        std::array<std::pair<const char*, ipc::StateFileWriter*>, 4> writers;
        ~FinishSaves() {
            for (const auto& [what, writer] : writers) {
                if (auto saved = writer->flush(); !saved) report(what, saved.error().code());
            }
        }
    } finish_saves{{{{"video settings save", &video_settings.writer()},
                     {"display description save", &display.writer()},
                     {"day/night save", day_night.writer()},
                     {"runtime settings save", runtime_settings.writer()}}}};
    // The wired IDR strategy the running worker last received.
    std::optional<ipc::IdrRecoveryStrategy> wired_idr;
    WiredWorker wired;
    policy.clear_worker_location = [&](bool withdraw) {
        if (!wired_provider) return;  // This worker has never received a provider, or already withdrew.
        wired.clear_location(withdraw);
        wired_fix_time = 0;
        if (withdraw) wired_provider = false;
    };
    Supervisor* supervisor_ptr = nullptr;
    // Apply now (#221): live insets through the running transport, one
    // controlled restart for reconnect-class settings, outcome as a signal.
    ipc::LiveApply live_apply{video_settings, display, margins, {
        [&](const config::LiveInsetsRequest& request) -> core::Result<void> {
            if (policy.active_transport == ipc::ProjectionTransport::wired) {
                if (wired.send_insets(request)) return {};
            } else if (policy.active_transport == ipc::ProjectionTransport::wireless) {
                // No relink inside a wireless session (#361).
                if (request.discovery_only) return {};
                if (auto* session = receiver.session()) {
                    session->queue_live_insets(request);
                    return {};
                }
            }
            return Error{ErrorCode::transport_closed};
        },
        [&] {
            const bool started = supervisor_ptr != nullptr && supervisor_ptr->request_restart();
            if (started) log_line_nonblocking("{\"event\":\"settings_restart\"}");
            return started;
        },
        [&bus_ptr](std::string_view outcome) {
            log_line_nonblocking(std::string{"{\"event\":\"settings_apply\",\"outcome\":\""} +
                                 std::string{outcome} + "\"}");
            if (bus_ptr != nullptr) {
                auto& service = bus_ptr->service();
                const auto event = ipc::LiveApply::diagnostic_for(outcome);
                service.emit_diagnostic(event.warning ? ipc::DiagnosticSeverity::warning : ipc::DiagnosticSeverity::info,
                                        event.name, service.registered_consumer().value);
            }
        },
        [&] { return runtime_settings.restart_pending(); },
        [&] { return runtime_settings.session_generation(); }}};
    policy.apply = &live_apply;
    ManagedWifi wifi{helper};
    ManagedBluetooth bluetooth{helper};
#ifdef AA_MANAGED_QA
    // Nothing polls the helper in a USB run, so a revoke must not wait for its proof.
    ManagedResourceHooks resource_hooks{qa::radio ? &wifi : nullptr, qa::radio ? &bluetooth : nullptr};
#else
    ManagedResourceHooks resource_hooks{&wifi, &bluetooth};
#endif
    // Managed wired approval (#455): in managed mode the directory also holds
    // the wired candidate the enrolment probe refused. It shares `phones` (and
    // with it the store binding); standalone keeps `phones` alone.
    trust::SteadyClock enrolment_clock{};
    app::WiredEnrolment managed_enrolment{store, enrolment_clock, phones, phones};
    const bool managed_mode = mode_policy.mode == ipc::ResourceMode::managed;
    ipc::PhoneDirectory& directory =
        managed_mode ? static_cast<ipc::PhoneDirectory&>(managed_enrolment) : phones;
    // The startup directory sync runs here, before the bus name is taken, so a
    // slow disk delays startup rather than the control loop (#455 review).
    if (managed_mode && !managed_enrolment.confirm_loaded()) {
        report("trust store directory sync", ErrorCode::trust_store_not_durable);
    }
    WiredWorker probe;
    // The sound of a managed phone session goes to infotainment (#235).
    // One AudioControl, whichever transport has the phone.
    ipc::AudioControl audio_control;
    tools::ManagedAudio managed_audio{audio_control, audio::kWirelessCreditWindow, log_line_nonblocking};
    tools::AudioRelay audio_relay{audio_control}; // to the wired worker
    auto bus = ipc::ControlBusService::start({ipc::current_uid(), true, mode_policy},
        {ids, directory, &receiver.confirmation(),
         projection_idr_gate(receiver, wired), &policy, {}, &margins, true, &day_night, &resource_hooks,
         managed_mode ? &audio_control : nullptr});
    if (!bus) {
        report("session control bus", bus.error().code());
        return 3;
    }
    bus_ptr = &bus.value();
    const RefusalReporter refusals{margins, bus.value()};

    std::error_code path_error;
#ifdef AA_MANAGED_QA
    policy.wireless = qa::radio;
    // The isolated USB bench omits both radio backends.
    auto& core = *bus.value().service().resource_grants();
    for (auto kind : {ipc::ResourceKind::wifi, ipc::ResourceKind::bluetooth}) {
        if (qa::radio) continue;
        const auto fence = core.pending_retire_fence(kind);
        if (!fence || !core.report_baseline_clean(*fence)) return 3;
    }
    const auto wired_executable = std::filesystem::read_symlink("/proc/self/exe", path_error)
                                      .parent_path() / "aa-qa-worker";
#else
    const auto wired_executable = std::filesystem::read_symlink("/proc/self/exe", path_error)
                                      .parent_path() / "aa-wired-receiver";
#endif
    const bool wired_available = !path_error && ::access(wired_executable.c_str(), X_OK) == 0;
    if (!wired_available) {
        // Reported once: wired projection is unavailable for this run.
        report("wired projection worker executable", ErrorCode::transport_unavailable);
    }
    const auto store_path = options.store_dir / "approved-phones.json";
    app::WirelessReceiver* const live_receiver = &receiver;
    const auto sync_wired_location = [&] {
        auto& source = bus.value().service().location();
        const bool provider = source.declared();
        const auto fix = source.current();
        const auto time = fix ? fix->monotonic_ms : 0;
        if ((provider != wired_provider || time != wired_fix_time) && wired.send_location(provider, fix)) {
            wired_provider = provider;
            wired_fix_time = time;
        }
    };
    const auto sync_wired_video = [&] {
        if (!sockets) return;
        auto& service = bus.value().service();
        if (service.resource_grants()) {
            sync_managed_video_broker(video_broker, service, wired.running());
            if (!wired.running()) {
                if (service.screen_retiring_attachment() != 0 && !wired.exiting()) {
                    service.report_screen_receiver_retired();
                }
                return;
            }
            if (!wired.sync_navigation_focus(service.phone_navigation_focus())) return;
            const bool open = service.screen_gate_open() && video_broker.has_connection();
            if (open) {
                const auto gen = video_broker.generation();
                if (gen != sockets->wired_video_generation) {
                    if (!wired.send_video_client(video_broker.client_fd(),
                                                 video_broker.state_fd(),
                                                 video_broker.limits())) {
                        return;
                    }
                    sockets->wired_video_generation = gen;
                }
                (void)wired.sync_screen(service.screen_generation(), service.screen_open_token());
            } else {
                if (!wired.sync_screen(service.screen_generation(), service.screen_open_token())) return;
                if (sockets->wired_video_generation != 0 && wired.clear_video_client()) {
                    sockets->wired_video_generation = 0;
                }
            }
            return;
        }
        if (!wired.running()) return;
        if (!wired.sync_navigation_focus(service.phone_navigation_focus())) return;
        if (!wired.sync_screen(service.screen_generation())) return;
        const auto gen = video_broker.generation();
        if (gen == sockets->wired_video_generation) return;
        if (video_broker.has_connection()) {
            if (wired.send_video_client(video_broker.client_fd(),
                                        video_broker.state_fd(),
                                        video_broker.limits())) {
                sockets->wired_video_generation = gen;
            }
        } else if (wired.clear_video_client()) {
            sockets->wired_video_generation = gen;
        }
    };
    const auto held_ports = [&] {
        std::vector<WiredCandidate> held;
        for (auto* worker : {&wired, &probe}) {
            if (const auto candidate = worker->held()) held.push_back(*candidate);
        }
        return held;
    };
    Supervisor supervisor{SupervisorPorts{
        [&](core::Milliseconds wait) -> core::Result<void> {
            // Sound from the wired worker and audiod's reports don't wait for the next tick.
            const std::array<int, 2> wake{audio_relay.descriptor(), audio_control.descriptor()};
            if (auto step = bus.value().cycle(wait, wake); !step) return step.error();
            audio_relay.poll();
            audio_control.poll(Runtime::Clock::now());
            return {};
        },
        [&]() -> ipc::ControlService& { return bus.value().service(); },
        policy,
        [&]() -> const std::vector<trust::ApprovedPhone>& { return store.phones(); },
        [&](const std::optional<WiredCandidate>& last) {
            return wired_available ? find_wired_candidates(store.phones(), last, kUsbDevices, held_ports())
                                   : std::vector<WiredCandidate>{};
        },
        [&](const WiredCandidate& candidate) {
            if (!sockets) return false;
            const auto profiles = video_settings.begin_phone(bus.value().service().viewport());
            if (profiles.empty()) return false;
            display.begin_phone(bus.value().service().viewport());
            const auto screen = margins.begin(config::offer_extents(profiles), false);
            wired_provider = false;
            wired_fix_time = 0;
            wired_day_night = day_night.generation();
            wired_idr = runtime_settings.idr_recovery(ipc::RuntimeSettings::Transport::wired);
            const auto worker_audio = managed_mode ? audio_relay.open() : ipc::SharedFd{};
            if (managed_mode && worker_audio.get() < 0) return false;
            // The worker logs the screen_description it advertises. A screen
            // that misses the pane floor in this offer is never launched.
            if (!screen || !wired.start(wired_executable, candidate, store_path,
                                        sockets->input.native_handle(), profiles, *screen,
                                        day_night.night(), runtime_settings.wired_worker_arguments(),
                                        screen_baseline.descriptor(), worker_audio.get())) {
                audio_relay.finish();
                margins.end();
                video_settings.end_phone();
                return false;
            }
            // Seed the worker before discovery. Retry a full socket on the next step.
            sync_wired_location();
            runtime_settings.begin_session(ipc::RuntimeSettings::Transport::wired);
            sockets->wired_video_generation = 0;
            sync_wired_video();
            return true;
        },
        [&] {
            if (wired.running()) return true;
            audio_relay.finish();
            bus.value().service().report_navigation_request(std::nullopt);
            margins.end();
            video_settings.end_phone();
            runtime_settings.end_session();
            return false;
        },
        [&] {
            wired.stop();
            audio_relay.finish();
            bus.value().service().report_navigation_request(std::nullopt);
            margins.end();
            video_settings.end_phone();
            runtime_settings.end_session();
        },
        [&] { wired.request_idr(); },
        [&](const WirelessKeep& keep, const std::optional<trust::TransportIdentity>& named) {
#ifdef AA_MANAGED_QA
            if (!qa::radio) return 3;
#endif
            if (!sockets) return 3;
            return run_wireless_projection(options, receiver, helper, bus.value(), named,
                                           deadline, sockets->video, sockets->input, totals, keep,
                                           &video_broker, &wireless_audio,
                                           bus.value().service().resource_grants() ? &wifi : nullptr,
                                           bus.value().service().resource_grants() ? &bluetooth : nullptr,
                                           managed_mode ? &managed_audio : nullptr);
        },
        [live_receiver] { return !live_receiver->session() && !live_receiver->bootstrapping(); },
        [&] {
            (void)video_broker.release_connection();
            if (managed_mode) sync_managed_video_broker(video_broker, bus.value().service(), false);
            sockets.reset();
        },
        [] { return running.load(); },
        [](const char* what, ErrorCode code) { report(what, code); },
        Supervisor::Clock::now,
        [&] {
            if (!sockets) return;
            (void)video_broker.poll(sockets->video);
            sync_wired_video();
            if (!wired.running()) return;
            sync_wired_location();
            // Live day/night (#221): forward a newer choice to the worker,
            // which sends it to the phone. A full channel retries next step.
            if (const auto generation = day_night.generation(); generation != wired_day_night) {
                const bool night = day_night.night();
                if (wired.send_night_mode(night)) {
                    wired_day_night = generation;
                    log_line_nonblocking(tools::day_night_forwarded_json(night));
                }
            }
            // Live wired.idr_recovery (#221, 1.11.0): forward a changed
            // strategy to the worker. A full channel retries next step.
            if (const auto strategy = runtime_settings.idr_recovery(ipc::RuntimeSettings::Transport::wired);
                strategy != wired_idr && wired.send_idr_recovery(strategy)) {
                wired_idr = strategy;
                log_line_nonblocking(std::string{"{\"event\":\"idr_recovery_forwarded\",\"strategy\":\""} +
                                     std::string{ipc::idr_recovery_strategy_name(strategy)} + "\"}");
            }
        },
        [&] {
            if (!sockets) return;
            if (auto released = video_broker.release_connection(&sockets->video);
                !released) {
                report("video listener drain", released.error().code());
            }
            sockets->wired_video_generation = video_broker.generation();
        },
        [&] { wireless_audio.reap(); },
        [&] {
            using Gate = ipc::VideoSettings::PhoneGate;
            const auto gate = video_settings.gate_phone();
            if (gate == Gate::newly_refused) {
                // Once per projection: the cause is the saved profile, not the transport.
                const auto& profile = video_settings.requested_profile();
                std::fprintf(stderr,
                             "aa-wireless-receiver: video profile %s: profile_unavailable "
                             "(not offered: absent from --video-profiles or refused by phones, "
                             "see ListVideoOptions); no phone session starts until another "
                             "profile is chosen\n",
                             profile.c_str());
                log_line("{\"event\":\"video_profile_unavailable\",\"profile\":\"" + profile + "\"}");
                auto& service = bus.value().service();
                service.emit_diagnostic(ipc::DiagnosticSeverity::error, "video_profile_unavailable",
                                        service.registered_consumer().value);
            }
            return gate != Gate::open;
        },
        [&] {
            if (!wired.force_keyframe()) report("wired keyframe request", ErrorCode::transport_closed);
        },
        [&] {
            if (!sockets || !wired.running()) return true;
            return drain_worker_status([&] { return wired.receive_profile_status(); },
                                       {live_apply, video_settings, margins, [&](std::optional<bool> request) {
                                           bus.value().service().report_navigation_request(request);
                                       }, [&](std::uint64_t paused_generation) {
                                           bus.value().service().report_screen_receiver_retired(paused_generation);
                                       }}, Supervisor::Clock::now());
        },
        [&] {
            return wired_available && managed_mode ? find_unknown_wired(store.phones(), kUsbDevices, held_ports())
                                                   : std::vector<UnknownWired>{};
        },
        [&](const std::string& port, bool return_only) {
            return probe.start_probe(wired_executable, port, store_path, return_only);
        },
        [&] { return probe.poll_probe(); },
        [&] { (void)probe.stop(); },
        [&](const trust::WiredIdentity& identity) {
            return managed_mode && managed_enrolment.note_refused(identity).has_value();
        },
        [&] {
            // Poll both, so each is reaped as soon as it can be.
            const bool wired_exiting = wired.exiting();
            return probe.exiting() || wired_exiting;
        },
        [&] { return probe.probe_candidate(); },
    }};
    supervisor_ptr = &supervisor;
    log_line("{\"event\":\"ready\",\"state\":\"pairing_only\"}");
    while (running.load() && Runtime::Clock::now() < deadline) {
        if (auto* grants = bus.value().service().resource_grants()) {
#ifdef AA_MANAGED_QA
            if (qa::radio)
#endif
            {
                wifi.poll(*grants);
                bluetooth.poll(*grants);
            }
        }
        const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(
            deadline - Runtime::Clock::now()).count();
        // An old endpoint can still be retiring between phone sessions.
        audio_control.poll(Runtime::Clock::now());
        const std::int64_t slice_cap =
            (sockets && video_broker.has_pending_handshake(sockets->video)) ? 5
            : audio_control.has_endpoint()                                 ? 20 : 50;
        const core::Milliseconds wait{std::clamp<std::int64_t>(remaining, 0, slice_cap)};
        // Keep the control bus and both radio proofs live while an orphan
        // still owns media. Do not open listeners or launch another worker.
        if (auto* grants = bus.value().service().resource_grants()) {
            const int before = screen_baseline.error();
            const bool proven = screen_baseline.poll(*grants, video_broker, sockets.has_value());
            if (const int error = screen_baseline.error(); error != before) {
                log_line_nonblocking(
                    error ? "{\"event\":\"screen_baseline_blocked\",\"errno\":" + std::to_string(error) + "}"
                          : std::string{"{\"event\":\"screen_baseline_cleared\"}"});
            }
            if (!proven) {
                if (!bus.value().cycle(wait)) return 3;
                continue;
            }
            (void)AudioBaseline::poll(*grants, screen_baseline.descriptor(),
                                      audio_control.has_endpoint() || wireless_audio.has_retiring() ||
                                          WirelessAudioLifecycle::has_abandoned() || wired.running() || wired.exiting() || probe.running() || probe.exiting());
        }
        if (const auto exit = supervisor.step(wait)) {
            supervisor.stop_approval();
            wired.stop();
            audio_relay.finish();
            settle_approval(bus.value());
            return *exit;
        }
    }
    supervisor.stop_approval();
    wired.stop();
    audio_relay.finish();
    settle_approval(bus.value());
    bus.value().service().shutdown();
    log_line("{\"event\":\"stopping\"}");
    return 0;
}

int receiver_main(int argc, char **argv) {
    if (argc == 2 && std::strcmp(argv[1], "--help") == 0) {
        std::fputs(usage, stdout);
        return 0;
    }
    std::string parse_error;
    const auto options = parse_options(argc, argv, &parse_error);
    if (!options) {
        if (!parse_error.empty())
            std::fputs(parse_error.c_str(), stderr);
        std::fputs(usage, stderr);
        return 2;
    }
    for (const auto& dropped : options->dropped_video_profiles) {
        log_line(aa::config::video_profile_dropped_json(dropped));
    }
    std::error_code fs_error;
    if (!std::filesystem::is_directory(options->store_dir, fs_error) || fs_error) {
        std::fputs("aa-wireless-receiver: --store-dir must name an existing directory\n", stderr);
        return 3;
    }
    aa::trust::ApprovedPhoneStore store{options->store_dir / "approved-phones.json"};
    if (auto loaded = store.load(); !loaded) {
        report("trust store", loaded.error().code());
        return 3;
    }
    // Goes on without Bluetooth admissions: the helper is offered nothing meanwhile.
    if (auto confirmed = store.confirm_loaded(); !confirmed)
        report("trust store directory sync", confirmed.error().code());
#ifdef AA_MANAGED_QA
    if (!options->pairing_only || !std::getenv("DBUS_SESSION_BUS_ADDRESS")) return 2;
    // A USB run asks for the helper on the bench's own bus, where there is none.
    auto helper = qa::radio ? helper::BusClient::system(store)
                            : helper::BusClient::private_bus(std::getenv("DBUS_SESSION_BUS_ADDRESS"), store);
#elif defined(AA_WIRELESS_ALLOW_HELPER_BUS_ADDRESS) && AA_WIRELESS_ALLOW_HELPER_BUS_ADDRESS
    const auto* same_uid_fixture = std::getenv("AA_WIRELESS_TEST_SAME_UID_HELPER");
    const auto open_private_helper =
        same_uid_fixture && std::strcmp(same_uid_fixture, "1") == 0
            ? aa::helper::BusClient::private_bus_for_test
            : aa::helper::BusClient::private_bus;
    auto helper = options->helper_address.empty()
                      ? aa::helper::BusClient::system(store)
                      : open_private_helper(options->helper_address, store);
#else
    auto helper = aa::helper::BusClient::system(store);
#endif
    if (!helper) {
        report("system helper connection", helper.error().code());
        return 3;
    }
#ifdef AA_MANAGED_QA
    const auto policy = ipc::resource_mode_from_admission(config::mode::Admission::test, qa::kConsumer);
#else
    // Installation admission still permits only standalone projection until row 10.
    const auto policy = ipc::resource_mode_from_admission(config::mode::Admission::standalone);
#endif
    using namespace std::chrono_literals;
    // Managed startup polls both fenced baselines even on a USB-first
    // selection. A late helper must not prevent the control bus from starting.
    if (policy->mode == ipc::ResourceMode::standalone) {
        // Leave one second of the startup budget for the final status RPC.
        const auto retry_until = Runtime::Clock::now() + 4s;
        for (auto delay = 50ms;; delay = std::min(delay * 2, 500ms)) {
            const auto status = helper.value()->status(aa::helper::Action::ap_status);
            if (status)
                break;
            const auto error = status.error().code();
            if (error == ErrorCode::helper_unavailable && helper.value()->connected() &&
                Runtime::Clock::now() + delay < retry_until) {
                std::this_thread::sleep_for(delay);
                continue;
            }
            report("org.custom.AndroidAutoSystemHelper AP status", error);
            return 3;
        }
    }
    struct sigaction action {};
    action.sa_handler = on_signal;
    ::sigemptyset(&action.sa_mask);
    if (::sigaction(SIGINT, &action, nullptr) != 0 || ::sigaction(SIGTERM, &action, nullptr) != 0) {
        std::fputs("aa-wireless-receiver: signal handler installation failed\n", stderr);
        return 3;
    }
    const auto deadline =
        options->duration_ms
            ? Runtime::Clock::now() + std::chrono::milliseconds{options->duration_ms}
            : Runtime::Clock::time_point::max();
    DiagnosticOutput output{options->diagnostics};
    aa::diagnostics::Diagnostics diagnostics{output};
    aa::session::SteadyClock clock;
    aa::trust::SteadyClock trust_clock;
    aa::trust::PairingPolicy phones{store, trust_clock};
    aa::ipc::RandomPairingIdSource ids;
    aa::app::WirelessReceiver receiver{
        {store, clock, diagnostics}, *helper.value(), aa::app::WirelessLink::Config{}};
    // One run for the whole process. Declared before the sockets and the sound
    // outputs, so it closes the record after them on every way out.
    const auto store_file = options->store_dir / "approved-phones.json";
    tools::RunRecord record{store_file, "wireless", tools::RunRecord::kExitWait,
                            tools::installed_run_marker(store_file, "wireless")};
    tools::RecordedRun recorded_run{record};
    if (options->pairing_only) {
        return run_managed(*options, store, *helper.value(), receiver, ids, phones, deadline, output, *policy,
                           recorded_run.totals);
    }
    std::optional<aa::trust::TransportIdentity> identity;
    for (const auto &phone : store.phones()) {
        if (phone.phone_id == options->phone &&
            std::holds_alternative<aa::trust::WirelessIdentity>(phone.identity))
            identity = phone.identity;
    }
    if (!identity) {
        std::fputs("aa-wireless-receiver: --phone-id is not an approved wireless identity\n",
                   stderr);
        return 3;
    }
    if (!check_projection_credentials()) return 3;
    const auto offers = standalone_margin_offers(*options);
    if (const auto refusal = invalid_operator_screen(*options, offers); !refusal.empty()) {
        std::fputs(refusal.c_str(), stderr);
        return 2;
    }
    config::ContentMargins margins{options->screen, offers};
    auto bus = aa::ipc::ControlBusService::start({aa::ipc::current_uid(), true},
                                                 {ids, phones, &receiver.confirmation(),
                                                  standalone_idr_gate(receiver), {}, {}, &margins});
    if (!bus) {
        report("session control bus", bus.error().code());
        return 3;
    }
    const RefusalReporter refusals{margins, bus.value()};
    auto sockets = ProjectionSockets::listen(*options);
    if (!sockets) {
        report("projection sockets", sockets.error().code());
        return 3;
    }
    return run_wireless_projection(*options, receiver, *helper.value(), bus.value(), *identity,
                                   deadline, sockets.value().video, sockets.value().input, recorded_run.totals);
}
} // namespace aa::wireless_receiver

int main(int argc, char **argv) {
#ifdef AA_MANAGED_QA
    if (!aa::qa::start(argc, argv)) return 2;
#else
    if (!aa::config::standalone_start(argc, argv, "AA-mode-v1:wireless")) return 2;
#endif
    aa::diagnostics::StdoutLogScope logging{aa::wireless_receiver::running};
    const int code = aa::wireless_receiver::receiver_main(argc, argv);
    const auto error = logging.log.finish();
    return aa::wireless_receiver::finish_process(code != 0 ? code : (error ? 1 : 0));
}
