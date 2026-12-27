// SPDX-License-Identifier: GPL-3.0-or-later
#include <aa/display/Display.hpp>
#include <aa/ipc/IdrRecovery.hpp>

#include "PresentationDeadlines.hpp"
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <utility>
#include <thread>

namespace aa::display {

namespace {

using aa::core::Milliseconds;

#if AA_DISPLAY_HAS_CONSUMER
// Production decode session: the real todo-23 consumer helper behind the
// DecodeSession seam (GStreamer stays in aareceiver-consumer's adapter).
// Compiled ONLY when aareceiver-consumer exists in this configuration
// (AA_DISPLAY_HAS_CONSUMER, set PRIVATE from that target): HelperSession
// references the helper's submit/pump/close/destruction, so guarding open()
// alone would still leave undefined symbols for every downstream link.
class HelperSession final : public DecodeSession {
public:
    explicit HelperSession(consumer::DecodeHelper helper) : helper_(std::move(helper)) {}

    [[nodiscard]] core::Result<void> submit(const ipc::VideoAccessUnit& unit) override {
        return helper_.submit(unit);
    }
    [[nodiscard]] core::Result<void> end_of_stream() override { return helper_.end_of_stream(); }
    [[nodiscard]] core::Result<std::size_t> pump(Milliseconds wait) override {
        return helper_.pump(wait);
    }
    [[nodiscard]] const consumer::DecodeReport& report() const noexcept override {
        return helper_.report();
    }
    void close() noexcept override { helper_.close(); }

private:
    consumer::DecodeHelper helper_;
};
#endif

constexpr std::size_t kReceiveBudget = 16;

} // namespace

DecodeSessionFactory helper_decode_sessions() {
#if AA_DISPLAY_HAS_CONSUMER
    return [](const consumer::DecodeConfig& config)
               -> core::Result<std::unique_ptr<DecodeSession>> {
        auto opened = consumer::DecodeHelper::open(config);
        if (!opened.has_value()) {
            return opened.error();
        }
        return std::unique_ptr<DecodeSession>(
            std::make_unique<HelperSession>(std::move(opened.value())));
    };
#else
    // Typed-unavailable factory (the rejecting_factory() convention): with no
    // aareceiver-consumer target in this configuration there is no decoder
    // backend to open, so every request fails channel_decode_unavailable -
    // the toolkit-free session logic still compiles AND links everywhere.
    return [](const consumer::DecodeConfig&)
               -> core::Result<std::unique_ptr<DecodeSession>> {
        return Error{ErrorCode::channel_decode_unavailable};
    };
#endif
}

struct DisplayController::Impl final {
    ipc::ControlBusClient& control;
    DecodeSessionFactory decode_sessions;
    FrameTarget& frames;
    DisplayConfig config{};
    std::optional<ipc::BusName> receiver{};
    protocol::VideoProfile active_caps{};
    DisplayState state{DisplayState::unavailable};
    core::ConsumerId consumer{};
    std::uint64_t frames_presented{0};
    std::uint64_t presented_before_session{0};
    bool helper_started{false};
    bool eof{false};
    std::optional<ipc::VideoConsumer> video{};
    std::unique_ptr<DecodeSession> session{};
    // Exactly one rejected AU is retained. While occupied, receive() is not
    // called: saturation applies source backpressure instead of dropping or
    // queueing later units, and this AU's metadata remains untouched.
    std::optional<ipc::VideoAccessUnit> pending_unit{};
    bool saw_video_unit{false};
    bool defer_decode{false};
    std::function<core::Result<void>()> acquire_decode_plan{};
    bool decode_refused{false};
    bool profile_reopen_pending{false};
    bool reopen_requested{false};
    std::optional<std::chrono::steady_clock::time_point> projection_started_at{};
    ipc::IdrRecoveryCoordinator idr_recovery{};

    [[nodiscard]] std::chrono::steady_clock::time_point now() const {
        return config.clock ? config.clock() : std::chrono::steady_clock::now();
    }

    void emit_diagnostic(std::string line) const {
        if (config.on_diagnostic) {
            config.on_diagnostic(std::move(line));
        }
    }

    void configure_receive_buffer(ipc::VideoConsumer& consumer,
                                  const protocol::VideoProfile& caps) const {
        if (const auto sized = consumer.configure_receive_buffer(caps); sized.has_value()) {
            emit_diagnostic(ipc::video_socket_buffer_json("consumer", sized.value(), caps));
            if (sized.value().has_warning()) {
                emit_diagnostic(ipc::video_socket_buffer_warning_json("consumer", sized.value(), caps));
            }
        }
    }

    // No decoder can play until an IDR opens one.
    [[nodiscard]] bool open_owed() const { return profile_reopen_pending || (reopen_requested && !session); }

    void observe_idr_recovery() {
        const auto current_time = now();
        const bool awaiting = session && session->report().awaiting_idr;
        const bool past_startup_grace =
            projection_started_at.has_value() &&
            (current_time - *projection_started_at) >= ipc::kIdrStartupGrace;
        const bool socket_waiting =
            video.has_value() && video->waiting_idr() &&
            (saw_video_unit || video->rejected() > 0 || video->suppressed() > 0 || past_startup_grace);
        if (awaiting || socket_waiting || open_owed()) {
            const char* reason = open_owed() ? "profile_reopen_failed"
                : awaiting ? "decode_awaiting_idr" : "video_consumer_waiting_idr";
            if (!idr_recovery.waiting()) {
                emit_diagnostic(ipc::idr_wait_started_json("consumer", reason));
            }
            idr_recovery.begin_wait(current_time);
            // Beside another consumer only that consumer may ask the receiver.
            if (config.screen_only) return;
            if (idr_recovery.try_request(current_time, state == DisplayState::projecting)) {
                const auto requested = control.request_idr_recovery();
                if (!requested.has_value()) {
                    // An idle link may become active at any point. Keep the
                    // normal cadence for that state and back off on I/O errors.
                    const bool backoff = requested.error().code() != ErrorCode::session_illegal_transition;
                    idr_recovery.note_request_failed(current_time, backoff);
                } else {
                    emit_diagnostic(ipc::idr_requested_json("consumer", reason));
                }
            }
            return;
        }
        if (idr_recovery.waiting()) {
            const auto recovered = idr_recovery.on_idr_delivered(current_time);
            if (recovered.recovered) {
                emit_diagnostic(ipc::idr_recovered_json("consumer", recovered.latency_ms,
                                                        recovered.episode_requests,
                                                        recovered.total_requests));
            }
        }
    }

    // #85 PR 7: each decode session is a stream generation for the presenter.
    std::uint64_t stream_generation{};
    PresentationDeadlines deadlines{};
    void begin_stream() {
        deadlines.clear();
        frames.on_video_stream(++stream_generation);
    }

    void on_decoded(const consumer::DecodedFrame& frame) {
        const auto ns = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(now().time_since_epoch()).count());
        if (!deadlines.present(frame, ns, [this](std::string line) { emit_diagnostic(std::move(line)); })) {
            return;
        }
        ++frames_presented;
        frames.on_frame(frame);
    }

    [[nodiscard]] core::Result<std::unique_ptr<DecodeSession>> open_decode(protocol::VideoProfile caps) {
        consumer::DecodeConfig decode{};
        decode.caps = caps;
        decode.on_completion = config.on_decode_completion;
        decode.backend = consumer::DecodeBackend::automatic;
        decode.on_frame = [this](const consumer::DecodedFrame& frame) { on_decoded(frame); };
        return decode_sessions(decode);
    }

    // The decoder failed to open under a managed plan. Keep audio and the
    // phone session while the display shows the refusal. A different path
    // needs a new user start or reopen_at_next_idr().
    void refuse_decode() {
        decode_refused = true;
        reopen_requested = false;
        drop_session();
    }

    void drop_session() {
        if (!session) return;
        deadlines.clear();
        pending_unit.reset();
        session->close();
        session.reset();
        frames.on_video_stream(0);
    }

    // A zero-copy session opens the decoder device on its own thread, after
    // the factory returned. A fault before it showed a picture is a failed
    // open (#487). An unresolved teardown still needs a restart.
    [[nodiscard]] bool deferred_open_failed() const {
        const auto& report = session->report();
        return report.deferred_open && report.worker_fault != ErrorCode::restart_required && defer_decode &&
               state == DisplayState::projecting && !eof && frames_presented == presented_before_session;
    }

    void release_media() noexcept {
        deadlines.clear();
        pending_unit.reset();
        saw_video_unit = false;
        profile_reopen_pending = false;
        reopen_requested = false;
        decode_refused = false;
        projection_started_at.reset();
        idr_recovery.reset();
        if (session) {
            session->close();
            session.reset();
            try {
                frames.on_video_stream(0);
            } catch (...) {
                // Presentation records must not fail media release.
            }
        }
        if (video.has_value()) {
            video->close();
            video.reset();
        }
        eof = false;
    }

    void clear_registration() noexcept {
        release_media();
        receiver.reset();
        consumer = core::ConsumerId{};
        helper_started = false;
        state = DisplayState::unavailable;
    }

    // Failed-stop reconciliation: exactly ONE GetState exchange, run ONLY
    // after a failed stop (never per pump/tick). The snapshot decides the
    // state per the decision table and releases or retains the media to
    // match: same consumer stopped -> media released, idle; still projecting
    // or the reconciliation itself failed -> media RETAINED, stop_failed;
    // different/zero consumer (lost registration) -> media released, consumer
    // id cleared, unavailable.
    void reconcile_failed_stop() noexcept {
        const auto snapshot = control.get_state();
        if (!snapshot.has_value()) {
            state = DisplayState::stop_failed;
            return;
        }
        if (snapshot.value().consumer == core::ConsumerId{} ||
            snapshot.value().consumer != consumer) {
            clear_registration();
            return;
        }
        if (snapshot.value().projection == ipc::ProjectionState::stopped) {
            release_media();
            state = DisplayState::idle;
            return;
        }
        state = DisplayState::stop_failed;
    }

    // Startup rollback: unwind the just-started remote projection with a
    // best-effort stop whose failure is reconciled exactly like an operator
    // stop failure (media already unwound by the caller); the caller always
    // preserves the ORIGINAL startup error. A confirmed stop simply keeps the
    // pre-start idle state.
    void rollback_projection_start() noexcept {
        if (config.screen_only) return;
        const auto stopped = control.stop_projection();
        if (!stopped.has_value()) {
            reconcile_failed_stop();
            return;
        }
        state = DisplayState::idle;
    }
};

core::Result<DisplayController> DisplayController::attach(Deps deps, DisplayConfig config) {
    auto impl = std::make_unique<Impl>(Impl{deps.control, std::move(deps.decode_sessions),
                                            deps.frames, std::move(config)});
    auto owner = impl->control.receiver_owner();
    if (!owner.has_value()) {
        return owner.error();
    }
    if (!owner.value().has_value()) {
        return DisplayController(std::move(impl));
    }
    if (impl->config.screen_only) {
        const auto capabilities = impl->control.get_extended_capabilities();
        if (!capabilities) return capabilities.error();
        const auto mode = capabilities.value().find("resources.mode");
        if (mode == capabilities.value().end() || mode->second != "managed") {
            return Error{ErrorCode::session_illegal_transition};
        }
        impl->receiver = std::move(owner.value().value());
        impl->state = DisplayState::idle;
        return DisplayController(std::move(impl));
    }
    const auto registered = impl->control.register_consumer(impl->config.consumer_name);
    if (!registered.has_value()) {
        return registered.error();
    }
    const auto viewport_set = impl->control.set_display_viewport(impl->config.viewport);
    if (!viewport_set.has_value()) {
        static_cast<void>(impl->control.unregister_consumer());
        return viewport_set.error();
    }
    impl->consumer = registered.value();
    impl->receiver = std::move(owner.value().value());
    impl->state = DisplayState::idle;
    return DisplayController(std::move(impl));
}

DisplayController::DisplayController(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

DisplayController::~DisplayController() { shutdown(); }

DisplayController::DisplayController(DisplayController&& other) noexcept = default;
DisplayController& DisplayController::operator=(DisplayController&& other) noexcept = default;

DisplayState DisplayController::state() const noexcept {
    return impl_ ? impl_->state : DisplayState::unavailable;
}

core::ConsumerId DisplayController::consumer() const noexcept {
    return impl_ ? impl_->consumer : core::ConsumerId{};
}

bool DisplayController::attached_to(const ipc::BusName& receiver) const noexcept {
    return impl_ && impl_->state != DisplayState::unavailable && impl_->receiver == receiver;
}

std::uint64_t DisplayController::frames_presented() const noexcept {
    return impl_ ? impl_->frames_presented : 0;
}

bool DisplayController::helper_started() const noexcept {
    return impl_ && impl_->helper_started;
}

const consumer::DecodeReport& DisplayController::decode_report() const noexcept {
    static const consumer::DecodeReport empty{};
    return impl_ && impl_->session ? impl_->session->report() : empty;
}

void DisplayController::defer_decode_until_video(std::function<core::Result<void>()> acquire_plan) noexcept {
    if (impl_) {
        impl_->defer_decode = true;
        impl_->acquire_decode_plan = std::move(acquire_plan);
    }
}

core::Result<void> DisplayController::start_projection(const ipc::VideoSocketPath& video_socket) {
    if (!impl_) {
        return Error{ErrorCode::transport_closed};
    }
    if (impl_->state != DisplayState::idle) {
        return Error{ErrorCode::session_illegal_transition};
    }
    if (!impl_->config.screen_only) {
        const auto started = impl_->control.start_projection();
        if (!started.has_value()) {
            return started.error();
        }
    }
    impl_->active_caps = impl_->config.caps;
    std::unique_ptr<DecodeSession> session;
    if (!impl_->defer_decode) {
        auto opened = impl_->open_decode(impl_->active_caps);
        if (!opened) {
            impl_->rollback_projection_start();
            return opened.error();
        }
        session = std::move(opened.value());
    }
    const auto budget = std::chrono::milliseconds{impl_->config.video_connect_budget.count};
    const auto give_up = std::chrono::steady_clock::now() + budget;
    const auto remaining = [&] {
        return Milliseconds{std::max<std::int64_t>(0, std::chrono::duration_cast<std::chrono::milliseconds>(
            give_up - std::chrono::steady_clock::now()).count())};
    };
    const auto connect = [&] {
        return ipc::connect_video_consumer(
            video_socket, ipc::VideoClientOptions{{.presentation_deadlines = true}, ipc::current_uid(), remaining()});
    };
    auto connected = connect();
    while (!connected && (connected.error().code() == ErrorCode::transport_unavailable ||
                          connected.error().code() == ErrorCode::timeout) &&
           std::chrono::steady_clock::now() < give_up) {
        std::this_thread::sleep_for(std::chrono::milliseconds{20});
        connected = connect();
    }
    if (!connected && connected.error().code() == ErrorCode::transport_closed) {
        // A pre-1.18 receiver closes after reading the opt-in. Retry the
        // handshake once with the legacy offer, keeping the same session.
        connected = ipc::connect_video_consumer(
            video_socket, ipc::VideoClientOptions{{}, ipc::current_uid(), remaining()});
    }
    if (!connected.has_value()) {
        if (session) session->close();
        impl_->rollback_projection_start();
        return connected.error();
    }
    connected.value().set_observer(impl_->config.on_video_endpoint);
    impl_->configure_receive_buffer(connected.value(), impl_->active_caps);
    impl_->saw_video_unit = false;
    impl_->projection_started_at = impl_->now();
    impl_->idr_recovery.reset();
    impl_->idr_recovery.set_strategy(ipc::IdrRecoveryStrategy::nudge);
    impl_->video.emplace(std::move(connected.value()));
    impl_->session = std::move(session);
    if (impl_->session) impl_->begin_stream();
    impl_->helper_started = static_cast<bool>(impl_->session);
    impl_->eof = false;
    impl_->state = DisplayState::projecting;
    return {};
}

core::Result<void> DisplayController::stop_projection() {
    if (!impl_) {
        return Error{ErrorCode::transport_closed};
    }
    if (impl_->state != DisplayState::projecting && impl_->state != DisplayState::stop_failed) {
        return Error{ErrorCode::session_illegal_transition};
    }
    const auto stopped = impl_->config.screen_only ? core::Result<void>{} : impl_->control.stop_projection();
    if (stopped.has_value()) {
        impl_->release_media();
        impl_->state = DisplayState::idle;
        return {};
    }
    // Failure: reconcile once through GetState and still return the ORIGINAL
    // stop error (the failure is reported even when the snapshot confirms the
    // stop landed and the state is recovered to idle).
    impl_->reconcile_failed_stop();
    return stopped.error();
}

void DisplayController::observe_projection_state(ipc::StateSnapshot snapshot) noexcept {
    if (!impl_ || snapshot.consumer != impl_->consumer ||
        snapshot.projection != ipc::ProjectionState::stopped ||
        (impl_->state != DisplayState::projecting && impl_->state != DisplayState::stop_failed)) {
        return;
    }
    impl_->release_media();
    impl_->state = DisplayState::idle;
}

core::Result<void> DisplayController::reopen_at_next_idr() {
    if (!impl_ || impl_->state != DisplayState::projecting) return Error{ErrorCode::session_illegal_transition};
    impl_->reopen_requested = true;
    // A path the display refused earlier may run now.
    impl_->decode_refused = false;
    if (!impl_->session) {
        // Nothing plays: the coordinator asks now and again until one opens.
        impl_->observe_idr_recovery();
        return {};
    }
    if (impl_->config.screen_only) return {};
    return impl_->control.request_idr_recovery();
}

core::Result<std::size_t> DisplayController::pump(Milliseconds wait) {
    if (!impl_) {
        return Error{ErrorCode::transport_closed};
    }
    const bool pumpable =
        impl_->state == DisplayState::projecting || impl_->state == DisplayState::stop_failed;
    if (!pumpable || !impl_->video.has_value()) {
        return Error{ErrorCode::session_illegal_transition};
    }
    // True when the fault needs no report: a requested reopen already
    // replaces the decoder that failed to open.
    const auto handle_worker_fault = [&] {
        if (impl_->session && impl_->session->report().worker_fault) {
            if (impl_->deferred_open_failed()) {
                if (impl_->reopen_requested) {
                    impl_->drop_session();
                    impl_->observe_idr_recovery();
                    return true;
                }
                impl_->refuse_decode();
                return false;
            }
            // A later Start must open a new owner and go through quarantine
            // admission. Release the faulted media even if the remote stop fails.
            impl_->release_media();
            static_cast<void>(stop_projection());
        }
        return false;
    };
    for (std::size_t step = 0; step < kReceiveBudget; ++step) {
        if (impl_->pending_unit.has_value()) {
            const auto retried = impl_->session->submit(impl_->pending_unit.value());
            if (!retried.has_value()) {
                const auto code = retried.error().code();
                if (code == ErrorCode::ipc_queue_full) {
                    // Still full: keep the sole pending AU and drain below.
                    break;
                }
                // IDR-resync discard and terminal failures are settled, not
                // retryable backpressure; never replay this AU on later pumps.
                impl_->pending_unit.reset();
                impl_->observe_idr_recovery();
                if (handle_worker_fault()) return std::size_t{0};
                return retried.error();
            }
            impl_->pending_unit.reset();
        }
        const auto status =
            impl_->video->receive(step == 0 ? wait : Milliseconds{0});
        if (!status.has_value()) {
            const auto code = status.error().code();
            if (code == ErrorCode::timeout) {
                break;
            }
            if (code == ErrorCode::transport_closed) {
                if (impl_->config.screen_only) {
                    // The session ended or restarts: release the decoder now,
                    // so the consumer can confirm this attachment retired.
                    impl_->clear_registration();
                    return status.error();
                }
                if (!impl_->eof && impl_->session) {
                    impl_->eof = true;
                    const auto ended = impl_->session->end_of_stream();
                    if (!ended.has_value()) {
                        if (handle_worker_fault()) return std::size_t{0};
                        return ended.error();
                    }
                }
                break;
            }
            impl_->observe_idr_recovery();
            return status.error();
        }
        if (status.value() != ipc::ReceiveStatus::complete || impl_->decode_refused) {
            continue;
        }
        impl_->saw_video_unit = true;
        const auto& unit = impl_->video->access_unit();
        if (impl_->session && unit.profile && *unit.profile == impl_->active_caps &&
            !impl_->reopen_requested) {
            impl_->profile_reopen_pending = false;
        }
        const bool reopen_now = impl_->reopen_requested && unit.idr;
        if (!impl_->session || reopen_now || (unit.profile && *unit.profile != impl_->active_caps)) {
            // A requested reopen (live path switch) stays owed until a
            // decoder opens or the path is refused, so a missing plan or a
            // decoder timeout retries it on the next IDR.
            if (!unit.idr) {
                if (impl_->open_owed()) { impl_->observe_idr_recovery(); }
                return Error{ErrorCode::channel_caps_unsupported};
            }
            if (impl_->acquire_decode_plan && !impl_->acquire_decode_plan()) {
                // Wait for a fresh IDR before retrying. The current decoder
                // can still pump samples it accepted before the profile change.
                impl_->profile_reopen_pending = true;
                break;
            }
            const auto profile = unit.profile.value_or(impl_->config.caps);
            auto opened = impl_->open_decode(profile);
            if (!opened) {
                const auto code = opened.error().code();
                if (code == ErrorCode::channel_decode_timeout ||
                    code == ErrorCode::channel_decode_quarantined) {
                    impl_->profile_reopen_pending = true;
                    impl_->observe_idr_recovery();
                } else if (impl_->defer_decode) {
                    impl_->refuse_decode();
                }
                return opened.error();
            }
            impl_->profile_reopen_pending = false;
            impl_->reopen_requested = false;
            const bool replaced = impl_->session != nullptr;
            if (impl_->session) impl_->session->close();
            if (replaced && impl_->config.after_decoder_replaced) {
                if (auto checked = impl_->config.after_decoder_replaced(); !checked.has_value()) {
                    opened.value()->close();
                    impl_->session.reset();
                    impl_->frames.on_video_stream(0);
                    return checked.error();
                }
            }
            impl_->session = std::move(opened.value());
            impl_->presented_before_session = impl_->frames_presented;
            impl_->helper_started = true;
            impl_->begin_stream();
            impl_->active_caps = profile;
            impl_->configure_receive_buffer(*impl_->video, impl_->active_caps);
        }
        impl_->deadlines.submit(unit.frame, unit.presentation_budget_ns);
        const auto submitted = impl_->session->submit(unit);
        if (!submitted.has_value()) {
            if (submitted.error().code() != ErrorCode::ipc_queue_full) {
                impl_->observe_idr_recovery();
                if (handle_worker_fault()) return std::size_t{0};
                return submitted.error();
            }
            // Copy before any subsequent receive can overwrite the consumer's
            // stable complete() state, then drain instead of reading ahead.
            impl_->pending_unit = impl_->video->access_unit();
            break;
        }
    }
    if (!impl_->session) {
        if (!impl_->decode_refused) impl_->observe_idr_recovery();
        return std::size_t{0};
    }
    auto frames = impl_->session->pump(wait);
    impl_->observe_idr_recovery();
    if (!frames.has_value()) {
        if (handle_worker_fault()) return std::size_t{0};
        return frames.error();
    }
    return frames.value();
}

void DisplayController::receiver_lost() noexcept {
    if (impl_) {
        impl_->clear_registration();
    }
}

void DisplayController::shutdown() noexcept {
    if (!impl_) {
        return;
    }
    if (impl_->config.screen_only) {
        // Nothing was registered or started.
    } else if (impl_->state == DisplayState::projecting || impl_->state == DisplayState::stop_failed) {
        // Best-effort contract teardown (stop + unregister) then media
        // release and cleared state - stop_failed is handled DIRECTLY here,
        // never via a temporary idle, and teardown runs no reconciliation.
        static_cast<void>(impl_->control.stop_projection());
        static_cast<void>(impl_->control.unregister_consumer());
    } else if (impl_->state == DisplayState::idle) {
        static_cast<void>(impl_->control.unregister_consumer());
    }
    receiver_lost();
}

core::Result<DisplayController> attach_test_only_autostart(const TestOnlyAutostart& gate,
                                                           DisplayController::Deps deps,
                                                           DisplayConfig config) {
    if (!is_test_only(gate)) {
        return Error{ErrorCode::invalid_argument};
    }
    auto& control = deps.control;
    auto controller = DisplayController::attach(std::move(deps), std::move(config));
    if (!controller.has_value()) {
        return controller.error();
    }
    if (controller.value().state() == DisplayState::unavailable) {
        return controller;
    }
    if (gate.before_start) {
        if (auto ready = gate.before_start(control); !ready) return ready.error();
    }
    const auto started = controller.value().start_projection(gate.video_socket);
    if (!started.has_value()) {
        return started.error();
    }
    return controller;
}

} // namespace aa::display
