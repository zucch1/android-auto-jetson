// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "AdmissionEvents.hpp"
#include "ManagedBluetooth.hpp"
#include "ManagedVideo.hpp"
#include "ManagedWifi.hpp"
#include "Media.hpp"
#include "../RunRecord.hpp"
#include "../ScreenGate.hpp"
#include "../day_night_event.hpp"
#include <aa/ipc/DayNightSettings.hpp>
#include <aa/ipc/LiveApply.hpp>
#include <aa/ipc/RuntimeSettings.hpp>
#include <aa/config/VideoProfiles.hpp>
#include <aa/ipc/VideoSettings.hpp>
#include <aa/app/WirelessReceiver.hpp>
#include <aa/ipc/ControlBusService.hpp>
#include <aa/ipc/IdrRecovery.hpp>
#include <aa/ipc/InputChannel.hpp>
#include <aa/ipc/VideoChannel.hpp>
#include <algorithm>
#include <csignal>
#include <limits>
#include <thread>

namespace aa::wireless_receiver {
// A healthy worker is gone 2 s after stop() (AudioRenderWorker::kStopDrain)
// plus closing the sink.
inline constexpr std::chrono::milliseconds kAudioStopLimit{5'000};

inline void on_signal(int) { running.store(false); }

// Before the bus goes away: report an approval that is still being written (#90).
inline void settle_approval(ipc::ControlBusService& bus) {
    if (!bus.settle_approval([] { return true; }))
        log_line("{\"event\":\"err\",\"detail\":\"approval_result_unknown\"}");
}

struct Runtime final {
    using Clock = std::chrono::steady_clock;
    app::WirelessReceiver& receiver;
    helper::BusClient& helper;
    ipc::ControlBusService& bus;
    ipc::VideoServer& video_server;
    ipc::InputServer& input_server;
    Media& media;
    // nullopt: admit whichever approved wireless phone the helper observes.
    std::optional<trust::TransportIdentity> identity;
    Clock::time_point deadline;
    std::optional<ipc::InputEndpoint> input{};
    tools::ScreenInputQueue queued_input{};
    std::optional<helper::Source> acquisition{};
    core::ConsumerId owner{};
    std::uint64_t confirmation{};
    Clock::time_point retry{}, attempt_until{};
    std::chrono::milliseconds backoff{250};
    bool attempting{}, failed{}, stopping{};
    // WirelessLink may destroy the session before returning a poll error.
    bool managed_session_established{};
    bool audio_failure_reported{};
    bool bus_failed{};
    bool in_audio_completions{};
    bool sending_location{};
    bool in_poll_{};
    std::optional<Error> pending_link_error_{};
    app::WiredSession* configured{};
    // The DayNightSettings generation the sensor sink holds.
    std::uint64_t day_night_seen{};
    // The RuntimeSettings generation this projection last applied (#221).
    std::uint64_t runtime_settings_seen{};
    // The current phone session's offer, most preferred first.
    const std::vector<protocol::VideoProfile>* offered_video_profiles{};
    std::optional<protocol::VideoProfile> logged_selection{};
    ipc::VideoSelectionWatchdog selection_watchdog{};
    tools::RunTotals* totals{};  // of the process; this projection adds its own
    std::chrono::milliseconds attempt_limit{15'000};  // shortened by a test
    std::function<void(bool session_live)> on_turn_for_test{};
    std::function<void()> on_mid_checkpoint_for_test{};
    std::function<void(app::WiredSession&, bool in_poll)> on_before_audio_completions_for_test{};
    std::function<void(app::WiredSession&, bool in_poll, const core::Result<void>& serviced)>
        on_after_audio_completions_for_test{};

    // A managed projection stops its media and leaves the shared bus alive.
    std::function<bool(ipc::StateSnapshot, const std::optional<trust::TransportIdentity>&)>
        keep_running{};
    // Non-null when running under the supervisor: borrows the supervisor-owned
    // consumer video connection instead of owning/closing it on wireless exit.
    ManagedVideoBroker* managed_video{};
    std::uint64_t managed_video_generation_{0};
    // The phone the current attempt admitted (the fixed identity, or the one observed).
    std::optional<trust::TransportIdentity> admitted{};

    tools::ScreenGate screen{};
    ManagedWifi* wifi{};
    ManagedBluetooth* bluetooth{};
    bool retiring_wifi{};
    std::optional<Clock::time_point> baseline_pending_until_{};
    bool input_admitted{};
    Clock::time_point input_accepted_at{};
    std::uint64_t input_epoch{};
    std::function<void()> on_before_screen_gate_open_for_test{};
    std::function<Clock::time_point()> input_bind_clock_for_test{};

    [[nodiscard]] Clock::time_point input_bind_now() const {
        return input_bind_clock_for_test ? input_bind_clock_for_test() : Clock::now();
    }

    void close_input_endpoint() noexcept {
        if (input) {
            input->close();
            input.reset();
        }
        input_admitted = false;
        input_accepted_at = {};
        input_epoch = 0;
    }

    // Managed mode (§4.4): poll the serialized video broker and immediately
    // service the local screen gate and input endpoint in the same turn so no
    // gate close can ever be discovered after the last local gate service.
    void service_managed_screen_gate(app::WiredSession* recovery_session) {
        if (!bus.service().resource_grants()) return;
        service_video_consumer(!recovery_session || !recovery_session->outbound_in_progress());
        const auto set_input = [&](bool visible) {
            close_input_endpoint();
            if (visible && on_before_screen_gate_open_for_test) {
                on_before_screen_gate_open_for_test();
            }
            std::vector<ipc::InputEvent> releases;
            const auto input_dropped = queued_input.set_gate(
                visible, bus.service().screen_open_token(), !visible ? &releases : nullptr);
            if (!visible && !releases.empty()) {
                screen.defer_releases(std::move(releases));
            }
            log_line_nonblocking(std::string{"{\"event\":\"screen_gate\",\"input_dropped\":"} +
                                 std::to_string(input_dropped) + "}");
        };
        if (recovery_session) {
            const auto screen_gen = bus.service().screen_generation();
            if (auto focus = screen.service(screen_gen, *recovery_session,
                                            media.video, set_input); !focus) {
                report("screen focus", focus.error().code());
            }
            if (!screen.visible() || !bus.service().screen_gate_open()) {
                close_input_endpoint();
            }
            if (screen.closed_at(screen_gen) && !media.video.attached() && !input.has_value()) {
                bus.service().report_screen_receiver_retired(screen_gen);
            }
        } else {
            close_input_endpoint();
            if (!media.video.attached()) {
                bus.service().report_screen_receiver_retired();
            }
        }
    }

    void service_video_consumer(bool may_install) {
        if (managed_video != nullptr) {
            (void)managed_video->poll(video_server);
            if (bus.service().resource_grants()) {
                sync_managed_video_broker(*managed_video, bus.service(), receiver.session() != nullptr);
                if (!may_install) return;
                if (!bus.service().screen_gate_open() || !managed_video->has_connection()) {
                    if (media.video.attached()) media.video.clear_producer();
                    managed_video_generation_ = 0;
                    return;
                }
                const auto gen = managed_video->generation();
                if (gen != managed_video_generation_ || !media.video.attached()) {
                    if (auto borrowed = managed_video->borrow()) {
                        media.video.install(std::move(borrowed.value()));
                        managed_video_generation_ = gen;
                    }
                }
                return;
            }
            if (!may_install) return;
            const auto gen = managed_video->generation();
            if (gen != managed_video_generation_) {
                if (managed_video->has_connection()) {
                    if (auto borrowed = managed_video->borrow()) {
                        media.video.install(std::move(borrowed.value()));
                        managed_video_generation_ = gen;
                    }
                } else {
                    media.video.clear_producer();
                    managed_video_generation_ = gen;
                }
            }
            return;
        }
        if (!may_install) return;
        if (bus.service().resource_grants()) return;
        auto producer = video_server.accept_consumer(core::Milliseconds{0});
        if (producer) media.video.install(std::move(producer.value()));
    }

    // Ends this projection. A managed projection's failure stays contained to
    // this transport: only a process-level cause (signal, deadline, stdout log
    // or bus failure) clears the process-wide flag the supervisor runs on.
    void stop_runtime(bool process = false) {
        stopping = true;
        if (process || !keep_running) running.store(false);
    }

    bool service_audio_failure() {
        if (!media.audio) return false; // a handoff's failure never ends the phone session
        media.audio->expire_reopen();
        const auto error = media.audio->failure();
        if (!error) return false;
        failed = true;
        stop_runtime();
        if (auto* live = receiver.session(); live && !live->failure()) {
            (void)live->fail(*error);
        }
        if (!audio_failure_reported) {
            audio_failure_reported = true;
            log_line_nonblocking(audio::audio_failure_event_json(
                "audio_sink_failure", error->code(), media.audio->failure_context()));
        }
        return true;
    }

    // Waits for the stopped audio worker, up to kAudioStopLimit, serving D-Bus
    // meanwhile. Gives up at once on one whose sink has already timed out.
    bool wait_audio_exited() {
        const auto until = Clock::now() + kAudioStopLimit;
        while (!media.audio->wait_exited_for(std::chrono::milliseconds{5})) {
            if (Clock::now() >= until || (media.audio->reopening() && media.audio->failure())) return false;
            if (!keep_running || bus_failed) continue;  // run() has shut the bus down, or it is gone
            if (auto step = bus.cycle(core::Milliseconds{0}); !step) {
                report("session bus dispatch", step.error().code());
                bus_failed = failed = true;
                running.store(false);
            }
            if (auto* grants = bus.service().resource_grants()) {
                if (wifi) wifi->poll(*grants);
                if (bluetooth) bluetooth->poll(*grants);
            }
            if (managed_video != nullptr) (void)managed_video->poll(video_server);
        }
        return true;
    }

    void retire_failed_write(app::WiredSession& session, Error error) {
        if (error.code() == ErrorCode::cancelled &&
            (!running.load() || Clock::now() >= deadline || stopping)) {
            stop_runtime();
            return;
        }
        if (in_poll_) {
            // A TCP checkpoint can run inside the session's own receive.
            // Unwind that poll before destroying the session or its transport.
            if (!pending_link_error_) pending_link_error_ = error;
            session.request_stop();
            return;
        }
        report("wireless link retired", error.code());
        defer();
    }

    void service_audio_completions_if_ready() {
        if (service_audio_failure() || in_audio_completions) return;
        auto* audio_session = receiver.session();
        if (!audio_session || audio_session != configured ||
            audio_session->outbound_in_progress() || audio_session->failure()) {
            return;
        }
        in_audio_completions = true;
        struct Guard {
            bool& active;
            ~Guard() { active = false; }
        } guard{in_audio_completions};
        if (on_before_audio_completions_for_test) {
            on_before_audio_completions_for_test(*audio_session, in_poll_);
        }
        const auto serviced = media.managed_audio
                                  ? media.managed_audio->service(*audio_session)
                                  : app::service_audio_completions(*audio_session, *media.audio, false);
        if (on_after_audio_completions_for_test) {
            on_after_audio_completions_for_test(*audio_session, in_poll_, serviced);
        }
        if (!serviced && !service_audio_failure()) {
            retire_failed_write(*audio_session, serviced.error());
        }
    }

    void checkpoint() {
        // Before anything that can return early: a phone that stopped reading,
        // or a link that is ending, must not hold up the reports or a revoke.
        if (media.managed_audio) {
            if (!receiver.session() || receiver.session() != configured) media.managed_audio->end();
            media.managed_audio->poll();
        }
        if (retiring_wifi) return; // The bounded ByeBye send can re-enter TCP work.
        if (!running.load() || Clock::now() >= deadline) stop_runtime();
        if (stopping) {
            if (auto* session = receiver.session()) session->request_stop();
            return;
        }
        // TCP send can re-enter this single-threaded checkpoint. Finish
        // writing the batch before dispatching a clear/withdrawal on D-Bus.
        if (sending_location || pending_link_error_) return;
        if (!receiver.session() || receiver.session() != configured) {
            bus.service().report_navigation_request(std::nullopt);
        }
        if (auto* session = receiver.session(); session && session != configured) {
            const bool managed = bus.service().resource_grants() != nullptr;
            screen = tools::ScreenGate{managed};
            queued_input.set_visible(!managed);
            configured = session;
            if (auto bound = media.bind(*session); !bound) {
                report("session media sinks", bound.error().code()); failed = true; stop_runtime();
            }
            if (managed) (void)session->set_screen_visible(false);
            // Day/night (#221): the newest choice is this session's first
            // night-mode report; nothing is sent before the phone asks for it.
            if (const auto* day_night = bus.service().day_night()) {
                if (const auto night = day_night->take(day_night_seen)) media.sensors.preset_night_mode(*night);
            }
            media.sensors.link_reset();
            session->set_location_offer([this] {
                return media.sensors.offer_location(bus.service().location().declared());
            });
            session->set_driving_status_offer([this] { return media.sensors.offer_driving_status(); });
            log_line_nonblocking(tools::day_night_session_start_json(media.sensors.night_mode()));
        }
        service_audio_completions_if_ready();
        if (!running.load() || Clock::now() >= deadline) stop_runtime();
        if (stopping) {
            if (auto* session = receiver.session()) session->request_stop();
            return;
        }
        receiver.set_io_checkpoint_interval(
            (media.video.has_pending() || media.audio_pending())
                ? std::chrono::milliseconds{5}
                : std::chrono::milliseconds{25});
        // Make a just-received request visible to this turn's D-Bus reads.
        if (auto* session = receiver.session()) {
            if (const auto request = session->take_navigation_request()) {
                bus.service().report_navigation_request(request);
            }
        }
        if (auto step = bus.cycle(core::Milliseconds{0}); !step) {
            report("session bus dispatch", step.error().code()); failed = true; stop_runtime(true);
        }
        if (wifi) wifi->monitor(*bus.service().resource_grants());
        if (bluetooth) bluetooth->monitor(*bus.service().resource_grants());
        const auto state = bus.service().state();
        if (stopping || (keep_running && !keep_running(state, admitted))) {
            stopping = true;
            if (wifi || bluetooth) {
                retiring_wifi = true;
                receiver.retire_wireless();
            } else if (auto* session = receiver.session()) session->request_stop();
            return;
        }
        auto* recovery_session = receiver.session();
        if (recovery_session) {
            if (auto focus = recovery_session->sync_navigation_focus(bus.service().phone_navigation_focus()); !focus) {
                retire_failed_write(*recovery_session, focus.error());
                return;
            }
        }
        if (bus.service().resource_grants()) {
            service_managed_screen_gate(recovery_session);
        } else if (recovery_session) {
            const auto set_input = [&](bool visible) {
                std::vector<ipc::InputEvent> releases;
                const auto input_dropped =
                    queued_input.set_visible(visible, !visible ? &releases : nullptr);
                if (!visible && !releases.empty()) {
                    screen.defer_releases(std::move(releases));
                }
                log_line_nonblocking(std::string{"{\"event\":\"screen_gate\",\"input_dropped\":"} +
                                     std::to_string(input_dropped) + "}");
            };
            if (auto focus = screen.service(bus.service().screen_generation(), *recovery_session,
                                            media.video, set_input); !focus) {
                report("screen focus", focus.error().code());
            }
        }
        if (recovery_session && media.sensors.location_requested() && !recovery_session->outbound_in_progress()) {
            sending_location = true;
            const auto sent = media.sensors.poll_location(bus.service().location().current());
            sending_location = false;
            if (!sent) {
                report("location batch", sent.error().code());
            } else if (sent.value()) {
                log_line_nonblocking("{\"event\":\"location_first_batch\"}");
            }
        }
        // Day/night (#221): a newer choice goes to the running session once
        // the phone has requested night mode; before that, and without a
        // session, it is stored as the next night-mode report.
        if (const auto* day_night = bus.service().day_night();
            day_night && (!recovery_session || !recovery_session->outbound_in_progress())) {
            if (const auto night = day_night->take(day_night_seen)) {
                if (!recovery_session) {
                    media.sensors.preset_night_mode(*night);
                    log_line_nonblocking(tools::day_night_event_json(*night, false));
                } else {
                    log_line_nonblocking(tools::day_night_event_json(*night, media.sensors.set_night_mode(*night)));
                }
            }
        }
        // Runtime settings (#221, 1.11.0): wireless.idr_recovery is live; the
        // next recovery step follows the new strategy.
        if (const auto* runtime_settings = bus.service().runtime_settings_policy();
            runtime_settings && runtime_settings->generation() != runtime_settings_seen) {
            runtime_settings_seen = runtime_settings->generation();
            const auto strategy = runtime_settings->idr_recovery(ipc::RuntimeSettings::Transport::wireless);
            media.video.set_idr_strategy(strategy);
            log_line_nonblocking(std::string{"{\"event\":\"idr_recovery_strategy\",\"strategy\":\""} +
                                 std::string{ipc::idr_recovery_strategy_name(strategy)} + "\"}");
        }
        auto* live_apply = bus.service().live_apply();
        if (live_apply) live_apply->tick(bus.service().viewport(), Clock::now());
        if (recovery_session && !recovery_session->outbound_in_progress()) {
            recovery_session->service_content_margins();
            // Apply now (#221): the phone's answer to live insets.
            while (const auto result = recovery_session->take_live_insets_result(std::chrono::steady_clock::now())) {
                if (live_apply) live_apply->insets_result(result->id, result->applied, Clock::now());
            }
            if (auto pending = recovery_session->service_pending_video_idr(); !pending) {
                report("idr recovery", pending.error().code());
            }
        }
        // Held video leaves on time even while the session is mid-send: the
        // release needs no session I/O (IDR requests wait for service_pending).
        if (auto held = media.video.release_held(); !held) {
            report("video held release", held.error().code());
            if (auto* live = receiver.session(); live && !live->failure()) { (void)live->fail(held.error()); }
        }
        if ((!recovery_session || !recovery_session->outbound_in_progress()) &&
            !media.video.idr_dispatching()) {
            if (auto pending_video = media.video.service_pending(); !pending_video) {
                report("video pending flush", pending_video.error().code());
                if (auto* live = receiver.session(); live && !live->failure()) {
                    (void)live->fail(pending_video.error());
                }
            }
        }
        if ((!recovery_session || !recovery_session->outbound_in_progress()) &&
            !media.video.idr_dispatching() && bus.service().consume_forced_keyframe_request()) {
            // A live video path switch (#221): force a focus-transition keyframe.
            if (const auto idr = media.video.request_idr_forced("settings_apply"); !idr) {
                report("idr recovery", idr.error().code());
                if (idr.error().code() == ErrorCode::channel_focus_restore_failed) {
                    if (auto* live = receiver.session(); live && !live->failure()) {
                        (void)live->fail(idr.error());
                    }
                }
            }
        }
        if ((!recovery_session || !recovery_session->outbound_in_progress()) &&
            !media.video.idr_dispatching() && bus.service().consume_idr_recovery_request()) {
            const auto idr = media.video.request_idr_external("consumer_ipc");
            if (!idr) {
                report("idr recovery", idr.error().code());
                if (idr.error().code() == ErrorCode::channel_focus_restore_failed) {
                    if (auto* live = receiver.session(); live && !live->failure()) {
                        (void)live->fail(idr.error());
                    }
                }
            }
        }
        auto* live_session = receiver.session();
        const bool session_ready = live_session &&
            live_session->state() == session::State::active && live_session->authenticated();
        const auto selected = live_session ? live_session->selected_video_profile() : std::nullopt;
        const bool has_selection = selected.has_value();
        auto* settings = bus.service().video_policy();
        if (settings && selected) settings->observe_phone(*selected);
        if (selected != logged_selection) {
            logged_selection = selected;
            if (selected && offered_video_profiles &&
                config::video_profile_downgraded(*offered_video_profiles, *selected)) {
                log_line_nonblocking(
                    config::video_profile_downgraded_json(offered_video_profiles->front(), *selected));
            }
        }
        if (selection_watchdog.check(session_ready, has_selection, Clock::now())) {
            if (settings) settings->phone_selection_timeout();
            log_media("video_selection_timeout",
                      ipc::video_selection_timeout_json(
                          ipc::kVideoSelectionWarningTimeout, offered_video_profiles ? offered_video_profiles->size() : 0));
        }
        // Owner loss is handled by WirelessConfirmation's confirmed-ACTIVE grace.
        // An explicit StopProjection by the still-live owner is immediate.
        if (stopping || (state.consumer.value && state.projection == ipc::ProjectionState::stopped)) {
            if (auto* session = receiver.session()) session->request_stop();
        }
        if (on_mid_checkpoint_for_test) { on_mid_checkpoint_for_test(); }
        if (bus.service().resource_grants()) {
            service_managed_screen_gate(receiver.session());
        } else {
            service_video_consumer(!recovery_session || !recovery_session->outbound_in_progress());
        }
        const bool managed_input = bus.service().resource_grants() != nullptr;
        const auto input_gate = queued_input.snapshot();
        const bool input_open =
            !managed_input || (screen.visible() && input_gate.admits_bound_input() &&
                               input_gate.open_token == bus.service().screen_open_token());
        if (input_open) {
            if (managed_input) {
                if (input && input_epoch != input_gate.epoch) close_input_endpoint();
                // Skip over stale connections, but never wait for a bind here.
                for (unsigned attempts = 0; !input_admitted && attempts < 16; ++attempts) {
                    if (!input) {
                        auto accepted = input_server.accept_sender(core::Milliseconds{0});
                        if (!accepted) break;
                        input.emplace(std::move(accepted.value()));
                        input_accepted_at = input_bind_now();
                        input_epoch = input_gate.epoch;
                    }
                    if (input_bind_now() - input_accepted_at >= tools::kInputBindTimeout) {
                        close_input_endpoint();
                        continue;
                    }
                    const auto token = input->receive_open_token(core::Milliseconds{0});
                    const bool expired =
                        input_bind_now() - input_accepted_at >= tools::kInputBindTimeout;
                    if (!expired && token && token.value() == input_gate.open_token) {
                        input_admitted = true;
                    } else if (!expired && !token && token.error().code() == ErrorCode::timeout) {
                        break;
                    } else {
                        close_input_endpoint();
                    }
                }
            } else if (!input) {
                auto accepted = input_server.accept_sender(core::Milliseconds{0});
                if (accepted) {
                    input.emplace(std::move(accepted.value()));
                    input_admitted = true;
                }
            }
            // Bound input work even if a consumer continuously floods its socket.
            for (unsigned i = 0; input && (!managed_input || input_admitted) && i < 8; ++i) {
                auto event = input->receive(core::Milliseconds{0});
                if (!event) {
                    if (event.error().code() != ErrorCode::timeout) {
                        if (managed_input) {
                            queued_input.release_held_for_epoch(input_epoch);
                        } else {
                            queued_input.release_held();
                        }
                        close_input_endpoint();
                    }
                    break;
                }
                if (receiver.active() &&
                    state.projection == ipc::ProjectionState::projecting) {
                    if (managed_input) {
                        queued_input.push_for_epoch(event.value(), input_epoch);
                    } else {
                        queued_input.push(event.value());
                    }
                } else {
                    queued_input.count_drop();
                }
            }
        } else {
            close_input_endpoint();
        }
        if (on_turn_for_test) { on_turn_for_test(receiver.session() != nullptr); }
    }
    void defer() {
        pending_link_error_.reset();
        bus.service().report_navigation_request(std::nullopt);
        if (auto* settings = bus.service().video_policy()) settings->retire_phone();
        selection_watchdog.reset();
        if (media.managed_audio) media.managed_audio->end();
        receiver.stop(); media.video.reset(); configured = nullptr; attempting = false; acquisition.reset();
        baseline_pending_until_.reset();
        const bool managed = bus.service().resource_grants() != nullptr;
        queued_input.set_visible(!managed);
        screen.clear_pending_releases();
        if (managed) {
            if (managed_video) managed_video->retire_active();
            close_input_endpoint();
            media.video.clear_producer();
            managed_video_generation_ = 0;
            bus.service().on_screen_session_ended();
            bus.service().report_screen_receiver_retired();
        }
        if (!identity || bus.service().resource_grants()) admitted.reset();
        // Only the initial wait may retry under this StartSession. The
        // supervisor retires this generation when the runtime returns.
        if (managed_session_established || (wifi && wifi->in_use()) || (bluetooth && bluetooth->in_use())) {
            stop_runtime();
            return;
        }
        retry = Clock::now() + backoff;
        backoff = std::min(backoff * 2, std::chrono::milliseconds{5000});
    }
    core::Result<void> admit(ipc::StateSnapshot state) {
        auto* grants = bus.service().resource_grants();
        if (grants) {
            const auto selected = bus.service().selected_session();
            if (!wifi || !identity || !selected || selected->transport != ipc::ProjectionTransport::wireless ||
                !grants->permits_session(ipc::ResourceKind::wifi, state.consumer) ||
                !grants->permits_session(ipc::ResourceKind::bluetooth, state.consumer)) {
                baseline_pending_until_.reset();
                stop_runtime();
                return Error{ErrorCode::session_illegal_transition};
            }
            if (bluetooth && !bluetooth->in_use()) {
                const auto begun = bluetooth->begin(*grants, state.consumer);
                if (!begun) {
                    if (begun.error().code() == ErrorCode::timeout) {
                        const auto now = Clock::now();
                        if (!baseline_pending_until_) {
                            baseline_pending_until_ = now + std::chrono::seconds{5};
                        }
                        if (now < *baseline_pending_until_) {
                            retry = now + std::chrono::milliseconds{100};
                            return {};
                        }
                        baseline_pending_until_.reset();
                        bluetooth->lost(*grants, "helper_unavailable");
                        return Error{ErrorCode::helper_unavailable};
                    }
                    baseline_pending_until_.reset();
                    return begun.error();
                }
                baseline_pending_until_.reset();
            }
        }
        // reconnect() stops the previous epoch and settles its denial before contacting the helper.
        if (!baseline_pending_until_) {
            if (identity) {
                const auto result = receiver.reconnect(bus.service(), *identity);
                media.video.reset(); configured = nullptr;
                if (!result) {
                    const auto code = result.error().code();
                    if (wifi && (code == ErrorCode::helper_unavailable || code == ErrorCode::timeout ||
                                 code == ErrorCode::helper_protocol_mismatch))
                        wifi->lost(*grants, "helper_unavailable");
                    return result.error();
                }
                admitted = identity;
            } else {
                auto result = receiver.reconnect_observed(bus.service());
                media.video.reset(); configured = nullptr;
                if (!result) return result.error();
                admitted = std::move(result.value());
            }
            // Keep handoff closed until the managed baseline check and AP acquisition succeed.
            if (wifi) receiver.stop();
        }
        auto status = helper.status(helper::Action::ap_status);
        if (!status) {
            baseline_pending_until_.reset();
            if (wifi) wifi->lost(*grants, "helper_unavailable");
            return status.error();
        }
        if (wifi && status.value() == helper::State::active) {
            baseline_pending_until_.reset();
            wifi->lost(*grants, "hardware_lost");
            return Error{ErrorCode::helper_rejected};
        }
        if (status.value() != helper::State::active) {
            if (confirmation == std::numeric_limits<std::uint64_t>::max())
                return Error{ErrorCode::invalid_argument};
            helper::Source source{state.consumer.value, ++confirmation};
            if (wifi) {
                const auto begun = wifi->begin(*grants, state.consumer);
                if (!begun) {
                    if (begun.error().code() == ErrorCode::timeout) {
                        const auto now = Clock::now();
                        if (!baseline_pending_until_) {
                            baseline_pending_until_ = now + std::chrono::seconds{5};
                        }
                        if (now < *baseline_pending_until_) {
                            retry = now + std::chrono::milliseconds{100};
                            return {};
                        }
                        baseline_pending_until_.reset();
                        wifi->lost(*grants, "helper_unavailable");
                        return Error{ErrorCode::helper_unavailable};
                    }
                    baseline_pending_until_.reset();
                    return begun.error();
                }
                baseline_pending_until_.reset();
                source = begun.value();
            }
            receiver.stop(); media.video.reset();
            const auto acquired = receiver.acquire_ap(bus.service(), source);
            if (!acquired) {
                if (wifi) wifi->lost(*grants, "helper_unavailable");
                return acquired.error();
            }
            // No reconnect here: acquisition owns the helper lease from now on.
            acquisition = source;
            retry = Clock::now();
        }
        attempting = true;
        attempt_until = Clock::now() + attempt_limit;
        log_line("{\"event\":\"wireless_admission\"}");
        return {};
    }
    int run() {
        // The saved driving_limits (#431) replaces the operator's flag, once per projection.
        if (const auto* settings = bus.service().runtime_settings_policy()) {
            media.sensors.set_driving_limits(settings->driving_limits());
        }
        while (!stopping) {
            const auto turn = Clock::now();
            checkpoint();
            if (stopping) break;
            const auto state = bus.service().state();
            const bool wants = state.consumer.value && state.projection == ipc::ProjectionState::projecting;
            if (wants && owner != state.consumer) {
                receiver.stop(); media.video.reset(); configured = nullptr; owner = state.consumer; attempting = false;
                acquisition.reset(); baseline_pending_until_.reset(); queued_input.set_visible(!bus.service().resource_grants());
                retry = turn; backoff = std::chrono::milliseconds{250};
            }
            if (!wants && state.consumer.value) {
                receiver.stop();
                if (configured || media.video.has_pending()) media.video.reset();
                configured = nullptr; attempting = false; acquisition.reset(); baseline_pending_until_.reset(); queued_input.set_visible(!bus.service().resource_grants());
            }
            // A bootstrap observed late in the attempt runs to its own bounded deadline: deferring
            // would deny it and leave the phone retrying against a fresh window (#161).
            if (wants && attempting && !receiver.session() && turn >= attempt_until && !receiver.bootstrapping()) {
                // Not an error code: name why the attempt deadline passed instead of retrying
                // silently (#160). No addresses or identities are logged.
                // Asked at expiry, before defer() stops the epoch: the link may have arrived since.
                log_line(admission_expired_json(acquisition.has_value(),
                    !acquisition && receiver.link_wait() == helper::BootstrapWait::no_bluetooth_link));
                defer();
            }
            // defer() ends a managed run. Admitting again on the way out would find the expired
            // attempt's own AP still up and give the Wi-Fi grant away as lost hardware.
            if ((wifi || bluetooth) && stopping) break;
            if (wants && !receiver.session() && !attempting && turn >= retry) {
                if (auto admitted = admit(state); !admitted) {
                    report("approved wireless admission", admitted.error().code()); defer();
                }
            }
            if (wants && acquisition && Clock::now() >= retry) {
                const auto status = helper.status(helper::Action::ap_status);
                if (!status) {
                    if (wifi) wifi->lost(*bus.service().resource_grants(), "helper_unavailable");
                    report("AP activation status", status.error().code());
                    defer();
                } else if (wifi && status.value() == helper::State::unavailable) {
                    wifi->activation_failed(*bus.service().resource_grants());
                    defer();
                } else if (status.value() == helper::State::active) {
                    if (wifi && !wifi->activated(*bus.service().resource_grants())) {
                        defer();
                        break;
                    }
                    const auto begun = receiver.begin(bus.service(), *acquisition);
                    acquisition.reset();
                    if (!begun) { report("AP handoff begin", begun.error().code()); defer(); }
                } else retry = Clock::now() + std::chrono::milliseconds{250};
            }
            if ((wifi || bluetooth) && stopping) break;
            pending_link_error_.reset();
            const auto polled = [&] {
                in_poll_ = true;
                struct Guard {
                    bool& active;
                    ~Guard() { active = false; }
                } guard{in_poll_};
                return receiver.poll(bus.service(), [this] { checkpoint(); });
            }();
            if (bus.service().resource_grants() && receiver.active()) managed_session_established = true;
            if (!polled || pending_link_error_) {
                if (!service_audio_failure()) {
                    const auto code = pending_link_error_ ? pending_link_error_->code()
                                                         : polled.error().code();
                    if (code == ErrorCode::ipc_queue_full ||
                        code == ErrorCode::channel_not_registered) {
                        log_line(media.audio
                                     ? app::poll_error_json(code, *media.audio, receiver.last_reject(),
                                                            receiver.last_queue_rejection())
                                     : app::poll_error_json(code, receiver.last_reject(),
                                                            receiver.last_queue_rejection()));
                    }
                    report("wireless link retired", code);
                    defer();
                }
            } else {
                service_audio_completions_if_ready();
            }
            if (on_turn_for_test) { on_turn_for_test(receiver.session() != nullptr); }
            if (receiver.active()) backoff = std::chrono::milliseconds{250};
            for (unsigned i = 0; i < 8; ++i) {
                if (bus.service().resource_grants() &&
                    (!screen.visible() || !bus.service().screen_gate_open())) {
                    break;
                }
                const auto event = queued_input.pop();
                if (!event) break;
                const auto live = bus.service().state();
                if (receiver.active() && live.consumer == owner &&
                    live.projection == ipc::ProjectionState::projecting) {
                    const auto sent = receiver.session()->submit_input(*event);
                    // A drag can generate a stream of moves. Give input its own
                    // rate limit and never wait for stdout on the session thread.
                    log_media("input_forwarded", sent
                        ? R"({"event":"input_forwarded","ok":"true"})"
                        : R"({"event":"input_forwarded","ok":"false"})");
                    if (!sent) {
                        queued_input.count_drop();
                        report("input forwarding", sent.error().code());
                        break;
                    }
                } else {
                    queued_input.count_drop();
                }
            }
            // TcpTransport::poll_receive() is intentionally unsupported, so
            // WirelessLink::poll() calls blocking session_->poll_transport(), which
            // runs this checkpoint() on TcpIo's configurable poll slices while TCP is idle.
            // While video frames or audio completions are outstanding, TcpIo uses 5 ms slices.
            const auto poll_step = (media.video.has_pending() || media.audio_pending())
                ? std::chrono::milliseconds{5}
                : std::chrono::milliseconds{10};
            if (!stopping && (!polled || !polled.value())) {
                std::this_thread::sleep_until(std::min(deadline, turn + poll_step));
            }
        }
        bus.service().report_navigation_request(std::nullopt);
        if (!keep_running) {
            running.store(false);
            // An approval still being written is reported first, below (#90).
            if (!bus.service().approval_pending()) bus.service().shutdown();
        }
        if (media.audio) media.audio->stop();
        if (media.managed_audio) media.managed_audio->end();
        receiver.stop();
        if (wifi) wifi->stopped(*bus.service().resource_grants());
        if (bluetooth) bluetooth->stopped(*bus.service().resource_grants());
        if (bus.service().resource_grants()) {
            if (managed_video) managed_video->retire_active();
            close_input_endpoint();
            media.video.clear_producer();
            managed_video_generation_ = 0;
            bus.service().on_screen_session_ended();
            bus.service().report_screen_receiver_retired();
        }
        if (on_turn_for_test) { on_turn_for_test(false); }
        if (!keep_running && bus.service().approval_pending()) {
            settle_approval(bus);
            bus.service().shutdown();
        }
        media.video.close();
        // finish() joins, which a sound output stuck in open() would make wait
        // forever. The caller parks such a worker (WirelessAudioLifecycle, #520).
        const auto finished = !media.audio ? core::Result<void>{}
                              : wait_audio_exited()
                                  ? media.audio->finish()
                                  : core::Result<void>{Error{ErrorCode::timeout}};
        if (!finished) {
            if (!audio_failure_reported) {
                audio_failure_reported = true;
                log_line(audio::audio_failure_event_json(
                    "audio_finish", finished.error().code(), media.audio->failure_context()));
            }
            failed = true;
        }
        log_line("{\"event\":\"stopping\",\"input_dropped\":" +
                 std::to_string(queued_input.dropped()) + "}");
        if (totals) {
            if (media.audio) totals->add_sound(media.audio->final_account());
            totals->pictures_dropped += media.video.dropped();
            totals->input_dropped += queued_input.set_visible(false);  // with what was still queued
        }
        if (const auto* writer = diagnostics::active_stdout_log.load();
            writer && writer->latched_error()) {
            failed = true;
        }
        return failed ? 1 : 0;
    }
};
} // namespace aa::wireless_receiver
