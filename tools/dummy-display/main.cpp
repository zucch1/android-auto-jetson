// SPDX-License-Identifier: GPL-3.0-or-later
#include <aa/config/InstallationMode.hpp>
#include "pipeline_options.hpp"
#include "producer_endpoint.hpp"
#include "../json_stdout.hpp"
#include "../media_playout_options.hpp"
#include "../video_capabilities.hpp"
#include <aa/config/VideoProfiles.hpp>
// Dummy display application (task 24): a Qt 6 test consumer for the REAL
// todo-21 session D-Bus contract. TEST-ONLY autostart is available solely via
// the explicit --test-only-autostart flag (aa::display::TestOnlyAutostart);
// this application NEVER installs or implies a production autostart entry
// (no systemd user unit, no XDG/desktop autostart) - the production UI
// handoff is todo 44. Input events travel the owner-ruled input socket
// (task 24 F3, execution-input-transport-decision.json) to the receiver's
// endpoint; the D-Bus contract stays control-only.
#include <aa/display/Display.hpp>
#include <aa/display/TelemetryWriter.hpp>
#include <aa/ipc/InputChannel.hpp>
#include <aa/ipc/TestVideoUiConfig.hpp>
#include <aa/ipc/VideoSettings.hpp>
#include "automatic_video.hpp"

#include "ProjectionWidget.hpp"
#include "content_pane.hpp"
#include "decode_loss.hpp"
#include "pump_timer.hpp"
#include "render_fault_exit.hpp"
#include "shutdown_outcome.hpp"
#include "signal_quit.hpp"
#include "test_control.hpp"
#include "test_location.hpp"
#include "update_pickup.hpp"
#include "video_path_report.hpp"
#include "choice_dialog.hpp"

#include <QApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QInputDialog>
#include <QShortcut>
#include <QQuickWindow>
#include <QTimer>
#ifdef AA_DISPLAY_ZERO_COPY
#include "ZeroCopyDisplay.hpp"
#include <aa/consumer/gpu/DecoderPrewarm.hpp>
#include <QSurfaceFormat>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace {

using aa::display::DisplayState;

// contract.semver "M.m.p" with major M, at least minor m. Malformed is false.
bool semver_at_least(std::string_view semver, std::uint64_t major, std::uint64_t minor) {
    const auto first = semver.find('.');
    const auto second = first == std::string_view::npos ? first : semver.find('.', first + 1);
    if (second == std::string_view::npos) return false;
    std::uint64_t have_major{};
    std::uint64_t have_minor{};
    if (!aa::tools::parse_uint64_strict(semver.substr(0, first), have_major) ||
        !aa::tools::parse_uint64_strict(semver.substr(first + 1, second - first - 1), have_minor)) {
        return false;
    }
    return have_major == major && have_minor >= minor;
}

std::string_view path_failure(aa::ErrorCode code) {
    switch (code) {
    case aa::ErrorCode::codec_unsupported: return "codec_unsupported";
    case aa::ErrorCode::colour_unsupported: return "colour_unsupported";
    case aa::ErrorCode::crop_unsupported: return "crop_unsupported";
    case aa::ErrorCode::restart_required: return "restart_required";
    case aa::ErrorCode::channel_decode_unavailable: return "runtime_missing";
    default: return "decode_failed";
    }
}

// display_error lines go through the telemetry writer once it is attached, so
// runtime error reporting on the GUI thread never waits on stdout either.
class ErrorReporter final {
public:
    void attach(aa::display::TelemetryWriter* writer) noexcept { writer_ = writer; }

    void begin_attempt() {
        emitted_ = 0;
        last_.reset();
    }

    void report(std::string_view stage, aa::ErrorCode code, std::string_view detail = {}) {
        const auto pair = std::pair{stage, code};
        if (emitted_ == 4 || last_ == pair) {
            return;
        }
        ++emitted_;
        last_ = pair;
        const auto code_str = aa::to_string(code);
        std::string line{};
        line.reserve(64 + stage.size() + code_str.size());
        line.append("{\"event\":\"display_error\",\"stage\":\"");
        line.append(stage);
        line.append("\",\"code\":\"");
        line.append(code_str);
        line.append("\"");
        if (!detail.empty()) {
            const auto json = QJsonDocument{QJsonArray{
                QString::fromUtf8(detail.data(), static_cast<qsizetype>(detail.size()))}}
                .toJson(QJsonDocument::Compact);
            line.append(",\"detail\":").append(json.constData() + 1,
                static_cast<std::size_t>(json.size() - 2));
        }
        line.append("}");
        if (writer_ != nullptr) {
            static_cast<void>(writer_->enqueue(std::move(line)));
            return;
        }
        line.push_back('\n');
        static_cast<void>(aa::tools::write_all(aa::tools::json_fd(), line));
    }

private:
    aa::display::TelemetryWriter* writer_{nullptr};
    unsigned emitted_{0};
    std::optional<std::pair<std::string_view, aa::ErrorCode>> last_{};
};

// Display-side control wiring (task 24 F2): the widget's F5/F6 shortcuts
// reach DisplayController::start_projection/stop_projection through this
// seam, so interactive start/stop travels the same real contract path as the
// test-only autostart. Status text is refreshed from the controller state.
class ControlWiring final : public aa::display::ProjectionControl {
public:
    ControlWiring(std::optional<aa::display::DisplayController>& controller,
                  aa::ipc::VideoSocketPath video, aa::display::qt_adapter::ProjectionWidget& widget,
                  ErrorReporter& errors, aa::display::TelemetryWriter& diagnostics,
                  std::function<void()> reset_video_projection, std::function<bool()> accepting)
        : controller_(controller), video_(std::move(video)), widget_(widget), errors_(errors),
          diagnostics_(diagnostics), reset_video_projection_(std::move(reset_video_projection)),
          accepting_(std::move(accepting)) {}

    void on_start_projection() override {
        if (!accepting_()) return;
        if (controller_ && controller_->state() == DisplayState::idle) reset_video_projection_();
        report("StartProjection", controller_ ? controller_->start_projection(video_)
                                               : unavailable());
    }

    void on_stop_projection() override {
        if (!accepting_()) return;
        const auto stopped = controller_ ? controller_->stop_projection() : unavailable();
        if (controller_ && (controller_->state() == DisplayState::idle ||
                            controller_->state() == DisplayState::unavailable)) {
            reset_video_projection_();
        }
        report("StopProjection", stopped);
    }

private:
    static aa::core::Result<void> unavailable() {
        return aa::Error{aa::ErrorCode::session_illegal_transition};
    }

    // Captures the result, refreshes the state text and reports a typed
    // failure ("<state>: <Operation> failed (<code>)") on stderr and through
    // the widget error setter; a successful recovery clears the error while
    // the success-state text stays owned by set_status(). The stderr line is
    // queued on its own writer: this runs on the GUI thread.
    void report(const char* operation, const aa::core::Result<void>& result) {
        const auto display_state = controller_ ? controller_->state() : DisplayState::unavailable;
        widget_.set_status(display_state);
        if (result.has_value()) {
            widget_.set_error(std::string_view{});
            return;
        }
        errors_.report(std::strcmp(operation, "StartProjection") == 0 ? "start" : "stop",
                       result.error().code());
        const auto state = aa::display::to_string(display_state);
        const auto code = aa::to_string(result.error().code());
        std::string message{};
        message.reserve(state.size() + code.size() + 32);
        message.append(state).append(": ").append(operation).append(" failed (");
        message.append(code).append(")");
        static_cast<void>(diagnostics_.enqueue(message));
        widget_.set_error(message);
    }

    std::optional<aa::display::DisplayController>& controller_;
    aa::ipc::VideoSocketPath video_;
    aa::display::qt_adapter::ProjectionWidget& widget_;
    ErrorReporter& errors_;
    aa::display::TelemetryWriter& diagnostics_;
    std::function<void()> reset_video_projection_;
    std::function<bool()> accepting_; // false during a restart exit
};

aa::display::testcontrol::Status probe_status(
    const std::optional<aa::display::DisplayController>& controller,
    aa::display::qt_adapter::ProjectionWidget& widget, const aa::ipc::InputSender& sender,
    std::uint64_t previous_frames) {
    aa::display::testcontrol::Status status{};
    status.frames_presented = previous_frames;
    status.frames_painted = widget.frames_painted();
    if (controller.has_value()) {
        status.state = controller->state();
        status.frames_presented += controller->frames_presented();
        status.helper_started = controller->helper_started();
        const auto& decode = controller->decode_report();
        status.frames_lost_retention = decode.frames_lost_retention;
        status.frames_lost_capacity = decode.frames_lost_capacity;
        status.frames_lost_eos = decode.frames_lost_eos;
        status.frames_lost_close = decode.frames_lost_close;
        status.frames_discarded_awaiting_idr = decode.frames_discarded_awaiting_idr;
        status.awaiting_idr = decode.awaiting_idr;
    }
    status.input_sent = sender.sent();
    status.input_dropped = sender.dropped();
    if (const auto failure = sender.last_failure()) {
        status.input_last_error = aa::to_string(*failure);
    }
    status.last_error = widget.error_text().toStdString();
    const QPixmap probe = widget.grab();
    status.render_ok = !probe.isNull();
    status.render_width = probe.width();
    status.render_height = probe.height();
    return status;
}

constexpr const char* kUsage =
    "usage: aa-dummy-display [--video-socket PATH] [--input-socket PATH]\n"
               "                        [--decoder software|hardware|auto] [--presentation cpu|gpu|zerocopy]\n"
               "                        [--video-path=automatic|gpu_zero_copy|gpu_blit|gpu_upload|nvdec_cpu|software]\n"
               "                        [--gpu-qualification-allowlist=FILE (gpu_zero_copy hardware tests only)]\n"
               "                        [--decode-worker]\n"
               "                        [--media-thread gui|worker] [--check-pipeline] [--list-video-capabilities]\n"
               "                        [--decoder-backend software|nvidia|automatic (legacy flag)]\n"
               "                        [--video-profiles WxH@FPS:CODEC,...]\n"
               "                        [--test-only-fixed-location] (synthetic GNSS, bench only, never for normal use)\n"
               "                        [--test-only-moving-location=still|speed|no-speed|zero-speed|\n"
               "                         still-speed|still-no-speed] (same, moving at 15 m/s or still)\n"
               "                        [--test-only-autostart] [--test-only-control-stdin]\n"
               "                        [--test-only-live-ui-config]\n"
               "\n"
               "TEST-ONLY Android Auto projection consumer.\n"
               "  F5 start projection   F6 stop projection\n"
               "  F7 toggle projection mode   F8 toggle wired   F9 toggle wireless (1.3+)\n"
               "  F1 toggle HUD         F11 toggle full screen   F4 apply saved settings now (1.10+)\n"
               "  Alt+D/N day/night (receiver 1.9+: night-mode sensor, applied live)\n"
               "  Alt+1/2/3 full/half/third pane, Alt+0 inspect full frame (live UI test)\n"
               "  arrows/enter/letters  forwarded as keys; left mouse button = touch\n";

void print_usage(std::FILE* stream) { std::fputs(kUsage, stream); }

} // namespace

// Runs the display; main() owns the stdout isolation and the process exit.
int display_main(int argc, char** argv) {
    const int json = aa::tools::json_fd();
    auto errors = std::make_shared<ErrorReporter>();

    bool test_autostart = false;
    bool test_fixed_location = false;
    std::optional<aa::display::testcontrol::TestLocation::Mode> test_moving_location;
    bool test_control_stdin = false;
    bool test_live_ui_config = false;
    std::string video_socket =
        aa::ipc::production_video_socket_path().value;
    std::string input_socket =
        aa::ipc::production_input_socket_path().value;
    aa::display::PipelineOptions pipeline;
    bool check_only = false;
    bool decode_worker = false;
    auto video_profiles = aa::config::default_video_profiles();
    for (int index = 1; index < argc; ++index) {
        if (std::strcmp(argv[index], "--test-only-autostart") == 0) {
            test_autostart = true;
        } else if (std::strcmp(argv[index], "--test-only-fixed-location") == 0) {
            test_fixed_location = true;
        } else if (const std::string_view arg{argv[index]}; arg.starts_with("--test-only-moving-location=")) {
            test_moving_location = aa::display::testcontrol::TestLocation::parse(arg.substr(28));
            if (!test_moving_location) {
                std::fputs("config_invalid: invalid --test-only-moving-location value\n", stderr);
                return 2;
            }
            test_fixed_location = true;
        } else if (std::strcmp(argv[index], "--test-only-control-stdin") == 0) {
            test_control_stdin = true;
        } else if (std::strcmp(argv[index], "--test-only-live-ui-config") == 0) {
            test_live_ui_config = true;
        } else if (std::strcmp(argv[index], "--video-socket") == 0 && index + 1 < argc) {
            video_socket = argv[++index];
        } else if (std::strcmp(argv[index], "--input-socket") == 0 && index + 1 < argc) {
            input_socket = argv[++index];
        } else if (const std::string_view arg{argv[index]}; arg.starts_with("--video-path=")) {
            if (!aa::display::parse_pipeline_option(pipeline, "--video-path", arg.substr(13))) {
                std::fputs("config_invalid: invalid --video-path value\n", stderr);
                return 2;
            }
        } else if (const std::string_view arg{argv[index]}; arg.starts_with("--gpu-qualification-allowlist=")) {
            if (!aa::display::parse_pipeline_option(pipeline, "--gpu-qualification-allowlist", arg.substr(30))) {
                std::fputs("config_invalid: invalid --gpu-qualification-allowlist value\n", stderr);
                return 2;
            }
        } else if ((std::strcmp(argv[index], "--video-path") == 0
                    || std::strcmp(argv[index], "--gpu-qualification-allowlist") == 0
                    || std::strcmp(argv[index], "--decoder-backend") == 0
                    || std::strcmp(argv[index], "--decoder") == 0
                    || std::strcmp(argv[index], "--presentation") == 0
                    || std::strcmp(argv[index], "--media-thread") == 0) && index + 1 < argc) {
            const std::string_view option{argv[index]};
            if (!aa::display::parse_pipeline_option(pipeline, option, argv[++index])) {
                std::fputs("aa-dummy-display: config_invalid: invalid pipeline option value\n", stderr);
                print_usage(stderr);
                return 2;
            }
        } else if (std::strcmp(argv[index], "--list-video-capabilities") == 0) {
            return aa::tools::write_all(json, aa::tools::list_video_capabilities()) ? 0 : 1;
        } else if (std::strcmp(argv[index], "--video-profiles") == 0 && index + 1 < argc) {
            auto parsed = aa::config::parse_video_profiles(argv[++index]);
            if (!parsed) { std::fputs("config_invalid: invalid --video-profiles\n",stderr); return 2; }
            video_profiles = std::move(parsed.value());
        } else if (std::strcmp(argv[index], "--decode-worker") == 0) {
            decode_worker = true;
        } else if (std::strcmp(argv[index], "--check-pipeline") == 0) {
            check_only = true;
        } else if (std::strcmp(argv[index], "--help") == 0 || std::strcmp(argv[index], "-h") == 0) {
            return aa::tools::write_all(json, kUsage) ? 0 : 1;
        } else {
            std::fprintf(stderr, "aa-dummy-display: unrecognized argument '%s'\n", argv[index]);
            print_usage(stderr);
            return 2;
        }
    }

    using aa::display::VideoPath;
    using aa::display::video_path_name;
    if (const auto refusal = aa::display::resolve_video_path(pipeline)) {
        std::fprintf(stderr, "%s: %s\n", aa::to_string(refusal->code).data(), refusal->message.c_str());
        return 2;
    }
    if (test_live_ui_config && pipeline.video_path != VideoPath::software) {
        std::fputs("--test-only-live-ui-config requires --video-path software\n", stderr);
        return 2;
    }
    const bool operator_path = pipeline.video_path || pipeline.legacy_request || pipeline.decoder_request ||
                               pipeline.presentation_explicit;
    const bool gpu_upload = pipeline.video_path == VideoPath::gpu_upload;
    const bool zero_copy = pipeline.video_path == VideoPath::gpu_zero_copy;
    if (gpu_upload || zero_copy) {
        const char* path = gpu_upload ? "gpu_upload" : "gpu_zero_copy";
        const auto rhi = qgetenv("QSG_RHI_BACKEND");
        const auto quick = qgetenv("QT_QUICK_BACKEND");
        if ((!rhi.isEmpty() && rhi != "opengl") || (!quick.isEmpty() && quick != "rhi")) {
            std::fprintf(stderr, "%s: opengl_rhi_unavailable: requires the OpenGL RHI\n", path);
            return 2;
        }
        QQuickWindow::setGraphicsApi(QSGRendererInterface::OpenGL);
    }
#ifdef AA_DISPLAY_ZERO_COPY
    const bool egl_conflict = !qgetenv("QT_XCB_GL_INTEGRATION").isEmpty() &&
                              qgetenv("QT_XCB_GL_INTEGRATION") != "xcb_egl";
    if (zero_copy || (!operator_path && !check_only && !egl_conflict)) {
        // §10: the import needs EGL on X11 (it failed under GLX, E11) and an
        // OpenGL ES context for samplerExternalOES.
        const auto integration = qgetenv("QT_XCB_GL_INTEGRATION");
        if (!integration.isEmpty() && integration != "xcb_egl") {
            std::fputs("gpu_zero_copy: runtime_missing (cause egl_on_x11): QT_XCB_GL_INTEGRATION must be xcb_egl\n",
                       stderr);
            return 2;
        }
        qputenv("QT_XCB_GL_INTEGRATION", "xcb_egl");
        QQuickWindow::setGraphicsApi(QSGRendererInterface::OpenGL);
        aa::display::pickup::configure_zero_copy();
        QSurfaceFormat format = QSurfaceFormat::defaultFormat();
        format.setRenderableType(QSurfaceFormat::OpenGLES);
        QSurfaceFormat::setDefaultFormat(format);
    }
#else
    if (zero_copy) {
        std::fputs("channel_unsupported_capability: gpu_zero_copy: not_built (cause AA_ENABLE_GPU_V4L2)\n", stderr);
        return 2;
    }
#endif
    const auto decoder_backend = pipeline.decoder == aa::display::Decoder::hardware
        ? aa::consumer::DecodeBackend::nvidia : pipeline.decoder == aa::display::Decoder::automatic
        ? aa::consumer::DecodeBackend::automatic : aa::consumer::DecodeBackend::software;
    std::vector<std::pair<aa::protocol::VideoCodec, aa::consumer::DecodeReport>> codec_reports;
    if (pipeline.legacy_decoder_backend) {
        const auto codec = video_profiles.front().codec;
        codec_reports.emplace_back(codec, aa::consumer::DecodeHelper::probe_backends(codec));
    } else {
        for (const auto& profile : video_profiles) {
            if (std::none_of(codec_reports.begin(), codec_reports.end(),
                    [&](const auto& item) { return item.first == profile.codec; })) {
                codec_reports.emplace_back(profile.codec, aa::consumer::DecodeHelper::probe_backends(profile.codec));
            }
        }
    }
    if (const auto refusal = aa::display::check_pipeline(pipeline, codec_reports)) {
        std::fprintf(stderr,"%.*s: %.*s\n",static_cast<int>(aa::to_string(refusal->code).size()),aa::to_string(refusal->code).data(),
            static_cast<int>(refusal->message.size()),refusal->message.data()); return 2;
    }
#ifdef AA_DISPLAY_ZERO_COPY
    std::optional<aa::display::zero_copy::Setup> zero_copy_setup;
    if (zero_copy) {
        auto prepared = aa::display::zero_copy::prepare(pipeline.gpu_qualification_allowlist, video_profiles,
                                                        !check_only);
        if (const auto* failure = std::get_if<aa::display::zero_copy::SetupFailure>(&prepared)) {
            std::fprintf(stderr, "%s: %s\n", aa::to_string(failure->code).data(), failure->message.c_str());
            return 2;
        }
        zero_copy_setup = std::get<aa::display::zero_copy::Setup>(std::move(prepared));
        if (zero_copy_setup->qualification) {
            std::fputs("gpu_zero_copy: QUALIFICATION RUN: provisional allowlist entries, not approved\n", stderr);
        }
    }
#endif
    if (check_only) {
        std::string status = "pipeline_available";
        if (pipeline.video_path) {
            status += " requested_video_path=";
            status += video_path_name(*pipeline.video_path);
            if (*pipeline.video_path != VideoPath::automatic) {
                status += " video_path=";
                status += video_path_name(*pipeline.video_path);
            }
        }
#ifdef AA_DISPLAY_ZERO_COPY
        if (zero_copy_setup) {
            status += zero_copy_setup->qualification ? " admission=qualification_harness" : " admission=production";
        }
#endif
        return aa::tools::write_all(json, status + "\n") ? 0 : 1;
    }
    std::atomic<VideoPath> effective_path{zero_copy ? VideoPath::gpu_zero_copy
        : gpu_upload ? VideoPath::gpu_upload
        : decoder_backend == aa::consumer::DecodeBackend::nvidia ? VideoPath::nvdec_cpu
        : decoder_backend == aa::consumer::DecodeBackend::software ? VideoPath::software
        : VideoPath::automatic};
    // Records name only a path that runs: none before an API-planned display
    // opens a decoder, and none after a refused open (#348).
    aa::display::TelemetryPath telemetry_path{operator_path ? effective_path.load() : VideoPath::automatic};
    const auto annotate = [&telemetry_path](std::string& line) { telemetry_path.annotate(line); };
    QApplication app(argc, argv);
    // SIGTERM/SIGINT quit the event loop, so the telemetry log is drained and
    // proven complete on a normal runner stop (#90 review 4).
    const auto quit_on_signal = aa::display::signal_quit::install();
    aa::ipc::InputSender sender{};
    sender.attach(aa::ipc::InputSocketPath{input_socket}, aa::ipc::current_uid());

    aa::display::DisplayConfig config{};
    config.consumer_name = aa::ipc::BusName{"org.custom.DummyDisplay1"};
    // Touch keeps the receiver's fixed 1280x720 input space. The viewport only
    // orders the automatic offer: a panel that fits 1080p60 says so (#186).
    constexpr aa::ipc::Viewport kInputViewport{1280, 720, 160};
    config.viewport = kInputViewport;
    if (const auto* screen = QGuiApplication::primaryScreen()) {
        config.viewport = aa::display::offer_viewport(kInputViewport, screen->size() * screen->devicePixelRatio());
    }
    config.caps = video_profiles.front();
    // Endpoint, decode and presentation telemetry is written by a background
    // thread: a slow stdout write must never stall the GUI thread that pumps,
    // decodes and paints (a stalled GUI thread shows up as a frozen display).
    // Raw write(2) on the JSON descriptor: no FILE lock, so a worker that
    // close() abandons on a stalled stdout cannot stall the process exit.
    aa::display::TelemetryWriter telemetry{[json](const std::string& line) {
        return aa::tools::write_all(json, line);
    }, 4096, annotate};
    // Gate consumers require this last line as proof the telemetry log is complete.
    telemetry.set_completion_record("{\"event\":\"telemetry_complete\"}");
    errors->attach(&telemetry);
    const auto annotate_diagnostic = [&effective_path](std::string& line) {
        const auto end = line.find_last_not_of("\r\n");
        if (end != std::string::npos) {
            line.insert(end + 1, " video_path=" + std::string(video_path_name(effective_path.load())));
        }
    };
    aa::display::TelemetryWriter diagnostics{aa::display::default_stderr_sink, 64, annotate_diagnostic};
    config.on_video_endpoint = [&telemetry](const aa::ipc::VideoEndpoint& event) {
        static_cast<void>(telemetry.enqueue(aa::ipc::video_endpoint_json(event)));
    };
    // What decode owners and the zero-copy presenter send goes through here:
    // an adopted owner can outlive everything declared in this function.
    const auto producers = std::make_shared<aa::display::ProducerEndpoint>(telemetry);
#ifdef AA_DISPLAY_ZERO_COPY
    if (zero_copy_setup) {
        auto& prewarm = *zero_copy_setup->runtime.prewarm;
        prewarm.set_log([producers](std::string line) { producers->enqueue(std::move(line)); });
        prewarm.start(aa::consumer::gpu::DecoderPrewarm::Trigger::startup);
    }
#endif
    config.on_decode_completion = [producers](const aa::consumer::DecodeCompletion& event) {
        producers->enqueue(aa::consumer::decode_completion_json(event));
    };
    config.on_diagnostic = [&telemetry](std::string line) {
        // Emission stamp at the source (CLOCK_MONOTONIC), as on the receiver.
        if (line.size() > 2 && line.front() == '{' && line.back() == '}') {
            const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
            line.pop_back();
            line += ",\"emit_ns\":" + std::to_string(ns) + "}";
        }
        static_cast<void>(telemetry.enqueue(std::move(line)));
    };

    aa::display::qt_adapter::ProjectionWidget widget(sender, config.caps);
    widget.set_input_viewport(kInputViewport.width, kInputViewport.height);
    widget.set_telemetry_writer(&telemetry);
    widget.set_status(DisplayState::unavailable);
    if (test_live_ui_config) {
        widget.enable_test_ui_config([&sender](aa::ipc::TestVideoUiCommand command) {
            return sender.send(aa::ipc::KeyEvent{static_cast<std::int32_t>(command), true}).has_value();
        });
    }
    if (gpu_upload) {
        widget.enable_gpu_upload(telemetry, [&app, &telemetry](std::string_view code, std::string_view cause) {
            aa::display::exit_on_render_fault(telemetry, code, cause, [&app] {
                QMetaObject::invokeMethod(&app, [&app] { app.exit(aa::display::kRestartRequiredExit); },
                                          Qt::QueuedConnection);
            });
        });
    }

    aa::display::DecodeSessionFactory decode_sessions = aa::display::helper_decode_sessions();
#ifdef AA_DISPLAY_ZERO_COPY
    aa::display::DecodeSessionFactory managed_zero_copy;
    // Only closed cause tokens go to the receiver.
    const auto zero_copy_cause = [](const aa::display::zero_copy::SetupFailure& failure) -> std::string_view {
        return failure.message.find("layout_unqualified") != std::string::npos
            ? "layout_unqualified" : path_failure(failure.code);
    };
    const auto zero_copy_setup_failure = [&](const aa::display::zero_copy::SetupFailure& failure) {
        errors->report("video_path_setup", failure.code);
        return zero_copy_cause(failure);
    };
    // The probe's route A setup, kept for the first `automatic` decoder.
    std::optional<aa::display::zero_copy::Setup> probed_setup;
    bool probed_prewarm = false;
#endif
#ifdef AA_DISPLAY_ZERO_COPY
    if (zero_copy) {
        widget.enable_zero_copy([producers](std::string line) { producers->enqueue(std::move(line)); },
                                aa::display::zero_copy_render_fault(producers, [&app] {
            QMetaObject::invokeMethod(&app, [&app] { app.exit(aa::display::kRestartRequiredExit); },
                                      Qt::QueuedConnection);
        }));
        aa::display::zero_copy::SessionHooks hooks;
        hooks.on_event = [producers](std::string line) { producers->enqueue(std::move(line)); };
        hooks.on_detach = widget.zero_copy_detach();
        decode_sessions = aa::display::zero_copy::decode_sessions(zero_copy_setup->runtime, std::move(hooks));
        const auto update_idle_ms = aa::display::pickup::configured_idle_ms();
        static_cast<void>(telemetry.enqueue(
            "{\"event\":\"gpu_zero_copy_runtime\",\"libv4l2\":\"" + zero_copy_setup->library +
            "\",\"admission\":\"" +
            (zero_copy_setup->qualification ? "qualification_harness" : "production") +
            "\",\"update_idle_ms\":" + (update_idle_ms ? std::to_string(*update_idle_ms) : "null") + "}"));
    }
#endif

    using aa::ipc::ControlBusClient;
    std::unique_ptr<ControlBusClient> client;
    bool contract_video_settings = false;
    bool contract_display_description = false;
    bool contract_apply_now = false;
    bool contract_runtime_settings = false;
    std::uint64_t video_projection = 0;
    bool path_running = false;
    // The unavailable-profile notice (#347). Every end of a wait interrupts
    // it, so a reply to an older query cannot bring it back (#353).
    aa::display::ProfileNoticeMonitor profile_notice;
    const auto show_notice = [&widget](const std::string& text) { widget.set_notice(text); };
    std::string recommended_path;
    aa::display::VideoPathReportQueue path_reports;
    // Automatic selection (#186). `automatic_zero_copy`: this decoder plan is
    // `automatic` resolved to zero copy, so a failure falls back to software.
    bool automatic_zero_copy = false;
    // Software may not take the larger automatic offer: the receiver is about
    // to replace that phone session with one it can sustain.
    bool software_waits_for_baseline = false;
    bool fallback_shown = false;
    std::optional<std::string> zero_copy_support; // the probe's cause; empty: usable
    const auto report_path = [&](std::string_view actual, std::string_view cause) {
        const bool falls_back = actual.empty() && automatic_zero_copy && cause != "restart_required";
        if (!path_reports.update(video_projection, actual, cause, falls_back)) return;
        if (falls_back) {
            fallback_shown = true;
            widget.set_error("Zero-copy video unavailable (" + std::string{cause} + "). Using software video.");
            static_cast<void>(telemetry.enqueue("{\"event\":\"video_path_fallback\",\"cause\":\"" +
                                                std::string{cause} + "\"}"));
        } else if (actual.empty()) {
            std::string message = "Video path unavailable (";
            message.append(cause).append(").");
            if (!recommended_path.empty()) {
                message.append(" Recommended path: ").append(recommended_path).append(".");
            }
            widget.set_error(message);
        } else if (std::exchange(fallback_shown, false)) {
            widget.set_error({});
        }
    };
    std::string planned_path;
    const auto reset_video_projection = [&] {
        telemetry_path.reset();
        path_reports.reset();
        video_projection = 0;
        planned_path.clear();
        recommended_path.clear();
        path_running = false;
        automatic_zero_copy = software_waits_for_baseline = false;
    };
    const auto acquire_decode_plan = [&]() -> aa::core::Result<void> {
        auto fetched = client->get_video_settings();
        if (!fetched) {
            errors->report("video_plan", fetched.error().code());
            return fetched.error();
        }
        auto& settings = fetched.value();
        std::uint64_t projection{};
        const auto& path = settings["planned.path"];
        if (!aa::tools::parse_uint64_strict(settings["projection"], projection) || projection == 0 ||
            (!operator_path && path != aa::ipc::kCopyVideo && path != aa::ipc::kSoftwareVideo &&
             path != aa::ipc::kZeroCopyVideo)) {
            errors->report("video_plan", aa::ErrorCode::ipc_malformed_request);
            return aa::Error{aa::ErrorCode::ipc_malformed_request};
        }
        if (video_projection != projection) path_reports.reset();
        video_projection = projection;
        planned_path = path;
        recommended_path = settings["recommended.path"];
        const bool automatic_path = !operator_path && settings["projection.path"] == aa::ipc::kAutomaticVideo;
        automatic_zero_copy = automatic_path && path == aa::ipc::kZeroCopyVideo;
        software_waits_for_baseline = !operator_path && path == aa::ipc::kSoftwareVideo &&
                                      settings["session.profile"] == aa::ipc::kAutomaticVideo &&
                                      settings["profile.operator_list"] == "false";
        return {};
    };
#ifdef AA_DISPLAY_ZERO_COPY
    // Review of #366: once a decoder teardown is unresolved the process may
    // not decode with NVIDIA again. Whenever the restart latch trips, the path
    // is reported restart_required with its cause, never applied, and the
    // display exits for a restart.
    // The exit comes at most 500 ms later on its own timer, or at once if the
    // receiver goes away; until then the pump stops decoding and only tries
    // to deliver that report.
    aa::display::TerminalReportExit terminal_report{[&app] { app.exit(aa::display::kRestartRequiredExit); }};
    const auto restart_for_latch = [&](std::string_view cause) {
        if (terminal_report.active()) return;
        terminal_report.begin(aa::display::TerminalReportExit::Clock::now(),
                              [&app](std::chrono::milliseconds delay, std::function<void()> fn) {
                                  QTimer::singleShot(delay, &app, std::move(fn));
                              });
        path_running = false;
        telemetry_path.refused();
        report_path({}, "restart_required");
        path_reports.seal();
        static_cast<void>(telemetry.enqueue("{\"event\":\"video_path_restart_required\",\"cause\":\"" +
                                            std::string{cause} + "\"}"));
    };
    // A live switch opens the new decoder first and closes the old one after
    // it. When that close left the zero-copy teardown unresolved, the switch
    // is not applied. An old owner that close() left running is watched on
    // each pump turn (decoder_path_watch below).
    config.after_decoder_replaced = [&]() -> aa::core::Result<void> {
        if (!aa::consumer::gpu::GpuPathState::process()->restart_required()) return {};
        restart_for_latch("video_path_switch_unresolved");
        return aa::Error{aa::ErrorCode::restart_required};
    };
    // The owner's own bound: final pickup, then its teardown deadline, and
    // one watched call that may be in progress at that deadline.
    const aa::consumer::gpu::ZeroCopyTiming owner_timing{};
    aa::display::DecoderPathWatch<aa::consumer::gpu::GpuPathState> decoder_path_watch{
        *aa::consumer::gpu::GpuPathState::process(),
        owner_timing.final_pickup + owner_timing.teardown + owner_timing.call_limit};
#endif
    // Review of #366 round 7: during a restart exit the display takes no new
    // work (apply, path or profile choices, receiver options, projection
    // start/stop, test-control settings).
    const auto accepting_work = [&] {
#ifdef AA_DISPLAY_ZERO_COPY
        return !terminal_report.active();
#else
        return true;
#endif
    };
    bool contract_phones_list = false;
    bool contract_pairing_outcomes = false;
    bool contract_projection_mode = false;
    aa::display::DecodeLossTelemetry decode_loss;
    auto factory = [&, inner = std::move(decode_sessions)](
                       const aa::consumer::DecodeConfig& decode_config)
        -> aa::core::Result<std::unique_ptr<aa::display::DecodeSession>> {
        errors->begin_attempt();
        path_running = false;
        auto effective_config = decode_config;
        effective_config.backend = decoder_backend;
        if (!operator_path && !planned_path.empty()) {
            effective_config.backend = planned_path == aa::ipc::kCopyVideo
                ? aa::consumer::DecodeBackend::nvidia : aa::consumer::DecodeBackend::software;
        }
        const bool dynamic_zero_copy = !operator_path && planned_path == aa::ipc::kZeroCopyVideo;
        if (software_waits_for_baseline && aa::display::exceeds_software_baseline(decode_config.caps)) {
            // Retried at the next IDR; the baseline phone session brings one.
            return aa::Error{aa::ErrorCode::channel_decode_timeout};
        }
        effective_config.gpu_upload = gpu_upload;
        if (decode_worker || gpu_upload) {
            effective_config.execution = aa::consumer::DecodeExecution::worker;
        }
        bool setup_refusal = false;
        auto open = [&]() -> aa::core::Result<std::unique_ptr<aa::display::DecodeSession>> {
#ifdef AA_DISPLAY_ZERO_COPY
            // After an unresolved decoder teardown no NVIDIA decoder opens in
            // this process (review of #366): terminal, the display restarts.
            if (effective_config.backend != aa::consumer::DecodeBackend::software &&
                aa::consumer::gpu::GpuPathState::process()->restart_required()) {
                setup_refusal = true;
                restart_for_latch("restart_pending");
                return aa::Error{aa::ErrorCode::restart_required};
            }
#endif
            if (!dynamic_zero_copy) {
#ifdef AA_DISPLAY_ZERO_COPY
                if (managed_zero_copy) {
                    widget.stop_gpu_upload();
                    managed_zero_copy = {};
                }
#endif
                return inner(effective_config);
            }
#ifdef AA_DISPLAY_ZERO_COPY
            if (egl_conflict || QQuickWindow::graphicsApi() != QSGRendererInterface::OpenGL) {
                setup_refusal = true;
                report_path({}, "runtime_missing");
                return aa::Error{aa::ErrorCode::channel_decode_unavailable};
            }
            if (!managed_zero_copy) {
                auto taken = std::exchange(probed_setup, std::nullopt);
                if (!taken) {
                    const std::array profiles{decode_config.caps};
                    auto prepared = aa::display::zero_copy::prepare({}, profiles, true);
                    if (const auto* failure = std::get_if<aa::display::zero_copy::SetupFailure>(&prepared)) {
                        setup_refusal = true;
                        report_path({}, zero_copy_setup_failure(*failure));
                        return aa::Error{failure->code};
                    }
                    taken = std::get<aa::display::zero_copy::Setup>(std::move(prepared));
                    taken->runtime.prewarm->set_log(
                        [producers](std::string line) { producers->enqueue(std::move(line)); });
                }
                auto& setup = *taken;
                if (!std::exchange(probed_prewarm, false)) {
                    setup.runtime.prewarm->start(aa::consumer::gpu::DecoderPrewarm::Trigger::startup);
                }
                widget.enable_zero_copy([producers](std::string line) { producers->enqueue(std::move(line)); },
                                        aa::display::zero_copy_render_fault(producers, [&app] {
                    QMetaObject::invokeMethod(&app, [&app] { app.exit(aa::display::kRestartRequiredExit); },
                                              Qt::QueuedConnection);
                }));
                aa::display::zero_copy::SessionHooks hooks;
                hooks.on_event = [producers](std::string line) { producers->enqueue(std::move(line)); };
                hooks.on_detach = widget.zero_copy_detach();
                managed_zero_copy = aa::display::zero_copy::decode_sessions(std::move(setup.runtime), std::move(hooks));
            }
            return managed_zero_copy(effective_config);
#else
            setup_refusal = true;
            report_path({}, "not_built");
            return aa::Error{aa::ErrorCode::channel_unsupported_capability};
#endif
        };
        auto opened = open();
        if (!opened.has_value()) {
            telemetry_path.refused();
            if (!setup_refusal) report_path({}, path_failure(opened.error().code()));
            bool exit_now = opened.error().code() == aa::ErrorCode::restart_required;
#ifdef AA_DISPLAY_ZERO_COPY
            exit_now = exit_now && !terminal_report.active(); // it exits after its report
#endif
            if (exit_now) {
                QTimer::singleShot(0, &app, [&app] { app.exit(aa::display::kRestartRequiredExit); });
            }
            return opened;
        }
        for (auto& line : decode_loss.begin_session()) {
            static_cast<void>(telemetry.enqueue(std::move(line)));
        }
        const auto selected = zero_copy || dynamic_zero_copy ? VideoPath::gpu_zero_copy
            : gpu_upload ? VideoPath::gpu_upload
            : opened.value()->report().nvidia_enabled ? VideoPath::nvdec_cpu : VideoPath::software;
        if (gpu_upload || zero_copy || selected != effective_path.load()) {
            widget.clear_video_frame();
        }
        effective_path.store(selected);
        telemetry_path.opened(selected);
        path_running = true;
        profile_notice.interrupt(show_notice);
        const bool legacy_fallback = effective_config.backend == aa::consumer::DecodeBackend::automatic &&
                                     selected == VideoPath::software;
        report_path(video_path_name(selected), legacy_fallback ? "hardware_unavailable" : "");
        if (legacy_fallback) {
            static_cast<void>(telemetry.enqueue("{\"event\":\"video_path_fallback\",\"cause\":\"hardware_unavailable\"}"));
        }
        telemetry.set_completion_record("{\"event\":\"telemetry_complete\"}");
        static_cast<void>(telemetry.enqueue("{\"event\":\"video_path_selected\"}"));
        return std::unique_ptr<aa::display::DecodeSession>(
            std::make_unique<aa::display::LossReportingDecodeSession>(
                std::move(opened.value()), decode_loss,
                [&telemetry, selected](std::string line) {
                    aa::display::annotate_video_path(line, selected);
                    static_cast<void>(telemetry.enqueue(std::move(line)));
                }, gpu_upload));
    };

    // Tells the receiver, before any projection, whether `automatic` may plan
    // zero copy here (1.25.0): the receiver makes the phone offer long before
    // a decoder opens. The machine is probed once per process. nvdec_cpu is
    // not reported (1.26.0): no probe short of decoding and painting 1080p60
    // here would show that this display keeps up on that path.
    const auto report_video_support = [&] {
        if (!zero_copy_support) {
#ifdef AA_DISPLAY_ZERO_COPY
            if (aa::consumer::gpu::GpuPathState::process()->restart_required()) {
                zero_copy_support = "restart_required";
            } else if (egl_conflict || QQuickWindow::graphicsApi() != QSGRendererInterface::OpenGL) {
                zero_copy_support = "runtime_missing";
            } else {
                // Every profile `automatic` offers for this path.
                const std::array profiles{aa::config::kZeroCopyVideoProfile, aa::config::kFallbackVideoProfile,
                                          aa::protocol::VideoProfile{800, 480, 30}};
                auto prepared = aa::display::zero_copy::prepare({}, profiles, true);
                if (const auto* failure = std::get_if<aa::display::zero_copy::SetupFailure>(&prepared)) {
                    zero_copy_support = zero_copy_cause(*failure);
                } else {
                    zero_copy_support = "";
                    probed_setup = std::get<aa::display::zero_copy::Setup>(std::move(prepared));
                    probed_setup->runtime.prewarm->set_log(
                        [producers](std::string line) { producers->enqueue(std::move(line)); });
                }
            }
#else
            zero_copy_support = "not_built";
#endif
            static_cast<void>(telemetry.enqueue("{\"event\":\"video_support\",\"path\":\"gpu_zero_copy\",\"cause\":\"" +
                                                *zero_copy_support + "\"}"));
        }
        if (const auto sent = client->report_video_support(aa::ipc::kZeroCopyVideo, *zero_copy_support); !sent) {
            errors->report("report_video_support", sent.error().code());
            return;
        }
#ifdef AA_DISPLAY_ZERO_COPY
        if (probed_setup && !probed_prewarm) {
            // Warm the decoder only when the saved choice will use it.
            auto settings = client->get_video_settings();
            if (settings && settings.value()["planned.path"] == aa::ipc::kZeroCopyVideo) {
                probed_prewarm = true;
                probed_setup->runtime.prewarm->start(aa::consumer::gpu::DecoderPrewarm::Trigger::startup);
            }
        }
#endif
    };

    const aa::ipc::VideoSocketPath video_path{video_socket};
    aa::display::TestOnlyAutostart gate{aa::display::TestOnlyAutostart::kMarker, video_path};
    aa::display::testcontrol::TestLocation test_location;
    if (test_moving_location) test_location.set(*test_moving_location);
    if (test_fixed_location) {
        gate.before_start = [&](ControlBusClient& registered) { return test_location.start(registered); };
    }
    std::optional<ControlBusClient> watcher;
    std::optional<aa::display::DisplayController> controller;
    // #272 bench only. Never synthesize a position in the receiver.
    QTimer location_timer;
    QObject::connect(&location_timer, &QTimer::timeout, [&] {
        if (!client) return;
        const auto sent = aa::display::testcontrol::push_location(*client, test_location.next());
        if (!sent) errors->report("test_location", sent.error().code());
    });
    QTimer pump_timer;
    QTimer margins_timer;
    margins_timer.setInterval(250);
    bool margins_pending = false;
    // Why the stored margins are not in use (offer_unchecked, #346).
    aa::display::MarginsReasonLine margins_reason;
    QObject::connect(&margins_timer, &QTimer::timeout, [&] {
        if (!margins_pending && controller->state() != DisplayState::projecting) return;
        const auto status = client->poll_content_margins_status();
        if (!status || !status.value()) return;
        const auto& fields = *status.value();
        widget.set_content_margins(aa::display::effective_margins(fields));
        const auto outcome = fields.find("outcome");
        if (!margins_pending) {
            if (const auto line = margins_reason.observe(fields, widget.error_text().toStdString())) {
                widget.set_error(*line);
            }
        }
        if (!margins_pending || outcome == fields.end() || outcome->second == "pending") return;
        margins_pending = false;
        margins_timer.setInterval(250);
        widget.set_error(outcome->second == "applied_live" ? "" : "Margins saved. Restart projection to apply.");
    });
    aa::display::pump::configure(pump_timer);
    std::uint64_t previous_frames = 0;
    const auto detach = [&] {
        pump_timer.stop();
        margins_timer.stop();
        margins_timer.setInterval(250);
        margins_pending = false;
        margins_reason.reset();
        // The client and its outstanding queries go with the receiver.
        profile_notice.reset(show_notice);
        widget.set_margin_shortcuts({});
        widget.set_day_night_shortcuts({});
        widget.set_content_margins(std::nullopt);
        previous_frames += controller->frames_presented();
        controller->receiver_lost();
        controller.reset();
        location_timer.stop();
        client.reset();
        contract_video_settings = false;
        contract_display_description = false;
        contract_apply_now = false;
        contract_runtime_settings = false;
        reset_video_projection();
        widget.set_status(DisplayState::unavailable);
        widget.set_error({});
    };
    bool attach_attempted = false;
    const auto poll_receiver = [&] {
        const bool client_disconnected = client && client->disconnected();
        if (client_disconnected) {
            detach();
        }
#ifdef AA_DISPLAY_ZERO_COPY
        // A restart exit: losing the receiver ends it, and nothing reattaches.
        if (terminal_report.active()) {
            if (controller && !client_disconnected && watcher.has_value()) {
                const auto owner = watcher->receiver_owner();
                if (!owner || !owner.value() || !controller->attached_to(*owner.value())) detach();
            }
            if (!controller) terminal_report.receiver_lost();
            return;
        }
#endif
        if (!watcher.has_value()) {
            auto connected = ControlBusClient::connect(ControlBusClient::Signals::ignore);
            if (!connected.has_value()) {
                errors->report("watch_receiver", connected.error().code());
                return;
            }
            watcher.emplace(std::move(connected.value()));
        }
        // Keep the owner's unique name on the controller's client pinned for
        // the lifetime of the registration, including during control calls.
        const auto owner = watcher->receiver_owner();
        if (!owner) {
            errors->report("watch_receiver", owner.error().code());
            watcher.reset();
            return;
        }
        if (controller) {
            if (!owner.value() || !controller->attached_to(*owner.value())) {
                detach();
            }
            return;
        }
        if (client_disconnected || !owner.value()) {
            return;
        }
        auto connected = ControlBusClient::connect(ControlBusClient::Signals::projection_and_pairing_results);
        if (!connected.has_value()) {
            errors->report("attach", connected.error().code());
            return;
        }
        attach_attempted = true;
        auto candidate = std::make_unique<ControlBusClient>(std::move(connected.value()));
        aa::display::DisplayController::Deps deps{*candidate, factory, widget};
        auto attached = test_autostart
                            ? aa::display::attach_test_only_autostart(gate, std::move(deps), config)
                            : aa::display::DisplayController::attach(std::move(deps), config);
        if (!attached.has_value()) {
            errors->report(test_autostart ? "autostart" : "attach", attached.error().code());
            return;
        }
        if (attached.value().state() == DisplayState::unavailable) {
            // The receiver vanished between the poll and the attach lookup.
            return;
        }
        if (!test_autostart && test_fixed_location) {
            if (auto ready = test_location.start(*candidate); !ready) {
                errors->report("test_location", ready.error().code());
                return;
            }
        }
        client = std::move(candidate);
        controller.emplace(std::move(attached.value()));
        if (test_fixed_location) location_timer.start(1000);
        // Feature-detect contract 1.2.0 capabilities; fall back cleanly to 1.1.0 when absent.
        contract_phones_list = false;
        contract_pairing_outcomes = false;
        contract_projection_mode = false;
        if (const auto caps = client->get_capabilities(); caps.has_value()) {
            const auto has_cap = [&caps](const char* key) {
                const auto it = caps.value().find(key);
                return it != caps.value().end() && it->second == "true";
            };
            contract_phones_list = has_cap("phones.list");
            contract_pairing_outcomes = has_cap("pairing.outcomes");
            contract_projection_mode = has_cap("projection.mode");
            contract_video_settings = has_cap("video.settings");
            // 1.8.0+: keys added since 1.7.0 are only in GetExtendedCapabilities
            // (GetCapabilities is frozen at 16 entries for older clients).
            const auto semver = caps.value().find("contract.semver");
            if (semver != caps.value().end() && semver_at_least(semver->second, 1, 8)) {
                if (const auto extended = client->get_extended_capabilities(); extended.has_value()) {
                    const auto extended_cap = [&extended](const char* key) {
                        const auto entry = extended.value().find(key);
                        return entry != extended.value().end() && entry->second == "true";
                    };
                    contract_display_description = extended_cap("display.description");
                    // 1.9.0: Alt+D / Alt+N drive the night-mode sensor (#221).
                    if (extended_cap("display.day_night")) {
                        widget.set_day_night_shortcuts([&](bool night) {
                            const auto set = client->set_day_night(night ? "night" : "day");
                            // not_durable: applied, only the save is uncertain.
                            return set.has_value() ||
                                   set.error().code() == aa::ErrorCode::trust_store_not_durable;
                        });
                    }
                    // 1.10.0: ApplySettingsNow (F4).
                    contract_apply_now = extended_cap("settings.apply_now");
                    // 1.11.0: runtime settings (test-only `runtime` command).
                    contract_runtime_settings = extended_cap("settings.runtime");
                    // 1.25.0: a command-line path keeps the baseline offer.
                    if (extended_cap("video.support") && !operator_path && !test_autostart) report_video_support();
                }
            }
            if (has_cap("display.live_margins") && !test_live_ui_config) {
                widget.set_margin_shortcuts([&](aa::config::ContentMargins::Geometry geometry) {
                    using Reply = aa::display::qt_adapter::ProjectionWidget::MarginReply;
                    if (margins_pending) return Reply{Reply::Status::dropped, {}};
                    const auto outcome = client->set_content_margins(geometry);
                    const auto reply = aa::display::testcontrol::Channel::margin_reply_for(outcome);
                    if (!outcome) {
                        widget.set_error("Could not change content margins");
                        return reply;
                    }
                    // An accepted request clears the receiver's reason: a
                    // later one is news again, even the same value.
                    margins_reason.reset();
                    if (outcome.value() == "pending") {
                        margins_pending = true;
                        margins_timer.setInterval(50);
                        widget.set_error("Waiting for phone to confirm margins");
                    } else {
                        widget.set_error("Margins saved. Restart projection to apply.");
                    }
                    return reply;
                });
                margins_timer.start();
            }
            if (contract_video_settings && !test_autostart) {
                controller->defer_decode_until_video(acquire_decode_plan);
            }
            if (contract_phones_list) {
                if (const auto phones = client->list_phones(); phones.has_value()) {
                    // Keep phone_id out of telemetry/evidence exports; emit only the count.
                    static_cast<void>(telemetry.enqueue(
                        "{\"event\":\"phones_listed\",\"count\":" +
                        std::to_string(phones.value().size()) + "}"));
                }
            }
        }
        errors->begin_attempt();
        widget.set_status(controller->state());
        widget.set_error({});
        pump_timer.start();
    };
    // Rearm after each poll so a delayed GUI tick cannot bunch up attempts.
    QTimer receiver_timer;
    receiver_timer.setTimerType(Qt::PreciseTimer);
    receiver_timer.setSingleShot(true);
    receiver_timer.setInterval(std::chrono::milliseconds{250});
    QObject::connect(&receiver_timer, &QTimer::timeout, [&] {
        attach_attempted = false;
        poll_receiver();
        // Find a new receiver quickly, but give a refused attach a second.
        receiver_timer.start(attach_attempted && !controller ? std::chrono::seconds{1}
                                                             : std::chrono::milliseconds{250});
    });
    ControlWiring controls{controller, video_path, widget, *errors, diagnostics, reset_video_projection, accepting_work};
    widget.set_projection_control(&controls);

    const auto toggle_receiver_option = [&](std::string_view transport) {
        if (!client || !controller || !accepting_work()) return;
        const auto caps = client->get_capabilities();
        if (!caps) {
            errors->report("capabilities", caps.error().code());
            return;
        }
        const auto value = [&](const std::string& key) -> std::string_view {
            const auto entry = caps.value().find(key);
            return entry != caps.value().end() ? std::string_view{entry->second} : std::string_view{};
        };
        const bool mode = transport.empty();
        if (value(mode ? "projection.mode" : "transport.control") != "true") {
            widget.set_error("Receiver does not support this control");
            return;
        }
        const auto result = mode
            ? client->set_projection_mode(value("projection.mode.current") == "projection_ready"
                                              ? "pairing_only" : "projection_ready")
            : client->set_transport_enabled(transport,
                                           value("transport." + std::string{transport} + ".enabled") != "true");
        if (result) {
            widget.set_error({});
        } else {
            errors->report(mode ? "projection_mode" : "transport_enabled", result.error().code());
            widget.set_error("Receiver rejected the setting");
        }
    };
    QShortcut mode_shortcut{QKeySequence{Qt::Key_F7}, &widget};
    QObject::connect(&mode_shortcut, &QShortcut::activated, [&] { toggle_receiver_option({}); });
    QShortcut wired_shortcut{QKeySequence{Qt::Key_F8}, &widget};
    QObject::connect(&wired_shortcut, &QShortcut::activated, [&] { toggle_receiver_option("wired"); });
    QShortcut wireless_shortcut{QKeySequence{Qt::Key_F9}, &widget};
    QObject::connect(&wireless_shortcut, &QShortcut::activated, [&] { toggle_receiver_option("wireless"); });

    // Saves a video path or profile (F12, F10 and the test-only `video`
    // command). A replaced profile ends the refusal the notice names, so a
    // settings reply queued before the save cannot bring it back (#353).
    const auto save_video_setting = [&](bool path, const std::string& value) {
        auto result = path ? client->set_video_path(value) : client->set_video_profile(value);
        if (result && !path) profile_notice.interrupt(show_notice);
        return result;
    };
    const auto choose_video = [&](bool path) {
        if (!accepting_work()) return;
        if (!client || !contract_video_settings) {
            widget.set_error("Receiver does not support video settings");
            return;
        }
        const auto options = client->list_video_options();
        const auto settings = client->get_video_settings();
        if (!options || !settings) {
            widget.set_error("Could not read video settings");
            return;
        }
        const auto& current = settings.value();
        const auto field = [&](std::string_view key) -> std::string {
            const auto entry = current.find(std::string{key});
            return entry == current.end() ? std::string{} : entry->second;
        };
        std::vector<std::string> values;
        QStringList labels;
        int selected = 0;
        const auto kind = path ? "path" : "profile";
        for (const auto& option : options.value()) {
            if (!option.contains("kind") || !option.contains("value") || !option.contains("reason") ||
                !option.contains("recommended") || option.at("kind") != kind) continue;
            const auto& value = option.at("value");
            if (value == field(path ? "requested.path" : "requested.profile")) selected = static_cast<int>(labels.size());
            values.push_back(value);
            const bool unavailable = option.contains("available") && option.at("available") == "false";
            labels.append(QString::fromStdString(value +
                (unavailable ? " (unavailable)  " : option.at("recommended") == "true" ? " (recommended)  " : "  ") +
                option.at("reason")));
        }
        if (labels.empty()) return;
        auto prompt = path ? QString{"Applies on the next projection start, or now with F4"}
                           : QString{"Applies in the next phone session, or now with F4 (restarts the session)"};
        if (path && operator_path) prompt += "\nThe command line sets the display path in this process.";
        if (path && !field("path.cause").empty()) {
            prompt += "\nLast path result: " + QString::fromStdString(field("path.cause"));
        }
        if (!path && field("profile.status") != "idle") {
            prompt += "\nPhone status: " + QString::fromStdString(field("profile.status"));
        }
        auto* const registered = client.get();
        const auto dialog = aa::display::make_choice_dialog(&widget, path ? "Video path" : "Picture profile",
                                                            prompt, labels, selected);
        const bool accepted = dialog->exec() == QDialog::Accepted;
        const auto row = labels.indexOf(dialog->textValue());
        if (!accepted || row < 0 || !client || client.get() != registered || !contract_video_settings) return;
        const auto& value = values[static_cast<std::size_t>(row)];
        const auto result = save_video_setting(path, value);
        widget.set_error(result ? "Saved for the next session" : "Could not save video settings");
    };
    // A projection with no decoder yet may be waiting on a saved profile the
    // receiver no longer offers (#347). The monitor reads GetVideoSettings with
    // nonblocking polls, so a stalled receiver cannot freeze the GUI.
    QTimer profile_timer;
    profile_timer.setInterval(std::chrono::milliseconds{250});
    QObject::connect(&profile_timer, &QTimer::timeout, [&] {
        const bool waiting = client && controller && contract_video_settings && !path_running &&
                             controller->state() == DisplayState::projecting;
        using Settings = aa::display::ProfileNoticeMonitor::Settings;
        using Options = aa::display::ProfileNoticeMonitor::Options;
        profile_notice.tick(
            waiting, aa::display::ProfileNoticeMonitor::Clock::now(),
            [&]() -> aa::core::Result<std::optional<Settings>> {
                if (!client) return aa::Error{aa::ErrorCode::transport_closed};
                return client->poll_video_settings();
            },
            [&]() -> aa::core::Result<std::optional<Options>> {
                if (!client) return aa::Error{aa::ErrorCode::transport_closed};
                return client->poll_video_options();
            },
            show_notice);
    });
    profile_timer.start();
    // Apply now (#221, 1.10.0): F4 applies the saved settings to the running
    // projection. A live path switch reopens the decoder at the keyframe the
    // receiver forces; the outcome is polled until it settles.
    QTimer apply_timer;
    apply_timer.setInterval(std::chrono::milliseconds{250});
    const auto apply_status_json = [](const std::map<std::string, std::string>& status) {
        // Receiver status keys and values are fixed lowercase tokens.
        std::string line = "{\"event\":\"settings_apply_status\"";
        for (const auto& [key, value] : status) line += ",\"" + key + "\":\"" + value + "\"";
        return line + "}";
    };
    QObject::connect(&apply_timer, &QTimer::timeout, [&] {
        if (!client || !contract_apply_now) {
            apply_timer.stop();
            return;
        }
        const auto status = client->get_apply_status();
        if (!status) return;
        const auto field = [&](const char* key) {
            const auto found = status.value().find(key);
            return found == status.value().end() ? std::string{} : found->second;
        };
        if (field("outcome") == "applying") return;
        apply_timer.stop();
        static_cast<void>(telemetry.enqueue(apply_status_json(status.value())));
        // partial: the live parts ran, the rest waits for the next projection.
        const auto outcome = field("outcome");
        if (outcome == "applied") {
            widget.set_error("");
        } else if (outcome == "partial" || outcome == "next_session") {
            widget.set_error((outcome == "partial" ? "Some settings apply at the next session ("
                                                   : "Settings apply at the next session (") +
                             field("reason") + ")");
        } else {
            widget.set_error("Settings not fully applied (" + field("reason") + ")");
        }
    });
    const auto apply_now = [&]() -> aa::core::Result<std::string> {
        if (!accepting_work()) return aa::Error{aa::ErrorCode::restart_required};
        if (!client || !contract_apply_now) {
            widget.set_error("Receiver does not support applying settings now");
            return aa::Error{aa::ErrorCode::session_illegal_transition};
        }
        auto outcome = client->apply_settings_now();
        if (!outcome) {
            errors->report("apply_settings_now", outcome.error().code());
            widget.set_error("Could not apply settings");
            return outcome;
        }
        static_cast<void>(telemetry.enqueue("{\"event\":\"settings_apply_requested\",\"outcome\":\"" +
                                            outcome.value() + "\"}"));
        if (outcome.value() == "applying") {
            const auto status = client->get_apply_status();
            if (status && status.value().contains("path") && status.value().at("path") == "switching" &&
                controller) {
                // Each path attempt reports afresh, even the same route or
                // cause as before (review of #356 P2-2).
                path_reports.reset();
                if (const auto reopened = controller->reopen_at_next_idr(); !reopened) {
                    errors->report("reopen_at_next_idr", reopened.error().code());
                }
            }
            widget.set_error("Applying settings");
            apply_timer.start();
        } else {
            widget.set_error(outcome.value() == "next_session" ? "Settings apply at the next session" : "");
        }
        return outcome;
    };
    QShortcut apply_shortcut{QKeySequence{Qt::Key_F4}, &widget};
    QObject::connect(&apply_shortcut, &QShortcut::activated, [&] { static_cast<void>(apply_now()); });
    QShortcut path_shortcut{QKeySequence{Qt::Key_F10}, &widget};
    QObject::connect(&path_shortcut, &QShortcut::activated, [&] { choose_video(true); });
    QShortcut profile_shortcut{QKeySequence{Qt::Key_F12}, &widget};
    QObject::connect(&profile_shortcut, &QShortcut::activated, [&] { choose_video(false); });

    QObject::connect(&pump_timer, &QTimer::timeout,
                     [&, telemetry_reported = false]() mutable {
        // A full queue or failed write loses measurement events: show it once.
        // Only on screen: a stream write here could block on the same stdout
        // that failed the writer, freezing the GUI thread it protects.
        if (!telemetry_reported && telemetry.failed()) {
            telemetry_reported = true;
            widget.set_error("telemetry failure: events undelivered");
        }
#ifdef AA_DISPLAY_ZERO_COPY
        // Restart exit: no more decoding, only the terminal path report.
        if (terminal_report.active()) {
            if (!client) {
                terminal_report.receiver_lost();
                return;
            }
            terminal_report.step(path_reports, video_projection, aa::display::TerminalReportExit::Clock::now(),
                                 [&](std::uint64_t projection, std::string_view path, std::string_view cause) {
                                     return client->report_video_path(projection, path, cause, operator_path);
                                 });
            return;
        }
#endif
        if (controller.has_value()) {
            if (client && controller->state() != DisplayState::unavailable) {
                for (int drained = 0; drained < 8; ++drained) {
                    const auto sig = client->wait_signal(aa::core::Milliseconds{0});
                    if (!sig.has_value()) {
                        break;
                    }
                    if (contract_projection_mode && sig.value().member == "StateChanged" &&
                        sig.value().projection == aa::ipc::ProjectionState::stopped &&
                        controller->state() == DisplayState::projecting) {
                        // A queued registration/stop signal may predate a newer StartProjection.
                        if (const auto snapshot = client->get_state(); snapshot) {
                            controller->observe_projection_state(snapshot.value());
                            if (controller->state() != DisplayState::projecting) profile_notice.interrupt(show_notice);
                            if (controller->state() == DisplayState::idle) reset_video_projection();
                            widget.set_status(controller->state());
                        }
                    } else if (contract_pairing_outcomes && sig.value().member == "PairingCompleted") {
                        static_cast<void>(telemetry.enqueue(
                            "{\"event\":\"pairing_completed\",\"request_id\":" +
                            std::to_string(sig.value().request.value) + ",\"outcome\":\"" +
                            sig.value().outcome + "\"}"));
                    } else if (!contract_pairing_outcomes &&
                               sig.value().member == "PairingClosed") {
                        // 1.1.0 has no terminal outcome. A 1.2.0 receiver sends it
                        // in PairingCompleted, so the pump never makes a blocking call.
                        static_cast<void>(telemetry.enqueue(
                            "{\"event\":\"pairing_outcome\",\"request_id\":" +
                            std::to_string(sig.value().request.value) +
                            ",\"outcome\":\"confirming\"}"));
                    }
                }
            }
            const auto previous_state = controller->state();
            const auto pumped = controller->pump(aa::core::Milliseconds{0});
            if (!pumped.has_value()) {
                const auto code = pumped.error().code();
                if (code != aa::ErrorCode::timeout &&
                    code != aa::ErrorCode::transport_queue_full &&
                    code != aa::ErrorCode::session_illegal_transition) {
                    if (path_running && code != aa::ErrorCode::ipc_consumer_rejected &&
                        code != aa::ErrorCode::channel_caps_unsupported) {
                        report_path({}, path_failure(code));
                        if (automatic_zero_copy && client && controller->state() != DisplayState::projecting) {
                            // The fault also ended the projection, so the path
                            // report may not arrive. Later starts from
                            // this process use software.
                            zero_copy_support = path_failure(code);
                            if (const auto sent = client->report_video_support(aa::ipc::kZeroCopyVideo,
                                                                              *zero_copy_support); !sent) {
                                errors->report("report_video_support", sent.error().code());
                            }
                        }
                        path_running = false;
                        telemetry_path.refused();
                    }
                    const auto& detail = controller->decode_report().upload_error_detail;
                    errors->report("pump", code, detail ? std::string_view{*detail} : std::string_view{});
                    if (!contract_video_settings && (code == aa::ErrorCode::codec_unsupported || code == aa::ErrorCode::colour_unsupported ||
                        code == aa::ErrorCode::crop_unsupported ||
                        // §14: an explicit path that cannot run stops with its reason.
                        (effective_path.load() == VideoPath::gpu_zero_copy &&
                                      (code == aa::ErrorCode::channel_unsupported_capability ||
                                       code == aa::ErrorCode::channel_decode_unavailable)))) {
                        QCoreApplication::exit(1);
                    }
                    if (effective_path.load() == VideoPath::gpu_zero_copy && code == aa::ErrorCode::restart_required) {
#ifdef AA_DISPLAY_ZERO_COPY
                        restart_for_latch("decoder_restart_required");
#else
                        QCoreApplication::exit(aa::display::kRestartRequiredExit);
#endif
                    }
                }
            }
            // An old zero-copy owner still retiring holds the path report
            // back (a live switch stays applying); the restart latch exits.
            bool hold_path_report = false;
            const auto terminal_started = [&] {
#ifdef AA_DISPLAY_ZERO_COPY
                return terminal_report.active();
#else
                return false;
#endif
            };
#ifdef AA_DISPLAY_ZERO_COPY
            switch (decoder_path_watch.tick(std::chrono::steady_clock::now())) {
            case aa::display::DecoderPathTick::report: break;
            case aa::display::DecoderPathTick::hold: hold_path_report = true; break;
            case aa::display::DecoderPathTick::restart: restart_for_latch(decoder_path_watch.cause()); break;
            }
#endif
            const auto state = controller->state();
            if (state != previous_state) widget.set_status(state);
            // A confirmed stop ends the wait before the next notice tick (#353).
            if (previous_state == DisplayState::projecting && state != DisplayState::projecting) {
                profile_notice.interrupt(show_notice);
            }
            if (state != previous_state && (state == DisplayState::idle || state == DisplayState::unavailable)) {
                // The decoder closed with its projection (also without a video plan).
                telemetry_path.reset();
            }
            if (video_projection != 0 && (state == DisplayState::idle || state == DisplayState::unavailable)) {
                reset_video_projection();
            } else if (client && video_projection != 0 && !hold_path_report && !terminal_started()) {
                const auto sent = path_reports.flush(
                    video_projection, aa::display::VideoPathReportQueue::Clock::now,
                    [&](std::uint64_t projection, std::string_view path, std::string_view cause) {
                        return client->report_video_path(projection, path, cause, operator_path);
                    });
                if (!sent) errors->report("report_video_path", sent.error().code());
                if (state == DisplayState::projecting && path_reports.take_reopen()) {
                    // The receiver now plans software: open it at the next IDR.
                    if (const auto reopened = controller->reopen_at_next_idr(); !reopened) {
                        errors->report("reopen_at_next_idr", reopened.error().code());
                    }
                }
            }
            for (auto& line : decode_loss.observe(controller->decode_report(),
                                                  std::chrono::steady_clock::now())) {
                static_cast<void>(telemetry.enqueue(std::move(line)));
            }
        }
    });
    poll_receiver();
    receiver_timer.start();

    std::unique_ptr<aa::display::testcontrol::Channel> control{};
    if (test_control_stdin) {
        control = std::make_unique<aa::display::testcontrol::Channel>(
            widget, [&] { return probe_status(controller, widget, sender, previous_frames); },
            &telemetry);
        control->set_description_hook([&](const std::map<std::string, std::string>& fields)
                                          -> std::optional<aa::core::Result<void>> {
            if (!accepting_work()) return aa::core::Result<void>{aa::Error{aa::ErrorCode::restart_required}};
            if (!client || !contract_display_description) return std::nullopt;
            return client->set_display_description(fields);
        });
        control->set_settings_hook([&](const std::vector<std::string>& tok) -> std::optional<std::string> {
            if (!accepting_work()) {
                return std::string{"{\"event\":\"err\",\"reason\":\"restart_pending\"}"}; // input is never echoed
            }
            // #431 bench: `location MODE` (the same modes) while projecting.
            if (tok[0] == "location" && tok.size() == 2 && test_fixed_location) {
                const auto mode = aa::display::testcontrol::TestLocation::parse(tok[1]);
                if (!mode) return std::string{"{\"event\":\"err\",\"cmd\":\"location\"}"};
                test_location.set(*mode);
                return std::string{"{\"event\":\"ok\",\"cmd\":\"location\"}"};
            }
            if (tok[0] == "apply" && tok.size() == 1) {
                const auto outcome = apply_now();
                return outcome ? "{\"event\":\"ok\",\"cmd\":\"apply\",\"outcome\":\"" + outcome.value() + "\"}"
                               : std::string{"{\"event\":\"err\",\"cmd\":\"apply\"}"};
            }
            if (tok[0] == "apply_status" && tok.size() == 1) {
                if (!client || !contract_apply_now) return std::string{"{\"event\":\"err\",\"cmd\":\"apply_status\"}"};
                const auto status = client->get_apply_status();
                return status ? apply_status_json(status.value())
                              : std::string{"{\"event\":\"err\",\"cmd\":\"apply_status\"}"};
            }
            // 1.11.0 (#221): `runtime` lists name=value; `runtime NAME VALUE`
            // sets one (VALUE `default` resets it). Input is never echoed.
            if (tok[0] == "runtime" && (tok.size() == 1 || tok.size() == 3)) {
                if (!client || !contract_runtime_settings) return std::string{"{\"event\":\"err\",\"cmd\":\"runtime\"}"};
                if (tok.size() == 1) {
                    const auto rows = client->get_runtime_settings();
                    if (!rows) return std::string{"{\"event\":\"err\",\"cmd\":\"runtime\"}"};
                    std::string line = "{\"event\":\"runtime_settings\"";
                    for (const auto& row : rows.value()) {
                        const auto name = row.find("name");
                        const auto value = row.find("value");
                        // Receiver tokens are lowercase words and numbers; skip anything else.
                        const auto plain = [](const std::string& text) {
                            return !text.empty() && std::all_of(text.begin(), text.end(), [](char c) {
                                return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '_';
                            });
                        };
                        if (name == row.end() || value == row.end() || !plain(name->second) || !plain(value->second)) {
                            continue;
                        }
                        line += ",\"" + name->second + "\":\"" + value->second + "\"";
                    }
                    return line + "}";
                }
                const auto set = tok[2] == "default" ? client->reset_runtime_setting(tok[1])
                                                     : client->set_runtime_setting(tok[1], tok[2]);
                if (set) return std::string{"{\"event\":\"ok\",\"cmd\":\"runtime\"}"};
                switch (set.error().code()) {
                case aa::ErrorCode::invalid_argument:
                    return std::string{"{\"event\":\"err\",\"cmd\":\"runtime\",\"reason\":\"invalid_args\"}"};
                case aa::ErrorCode::trust_store_not_durable:
                    return std::string{"{\"event\":\"ok\",\"cmd\":\"runtime\",\"reason\":\"not_durable\"}"};
                default: return std::string{"{\"event\":\"err\",\"cmd\":\"runtime\",\"reason\":\"failed\"}"};
                }
            }
            if (tok[0] == "video" && tok.size() == 3 && (tok[1] == "path" || tok[1] == "profile")) {
                if (!client || !contract_video_settings) return std::string{"{\"event\":\"err\",\"cmd\":\"video\"}"};
                const auto set = save_video_setting(tok[1] == "path", tok[2]);
                return set ? std::string{"{\"event\":\"ok\",\"cmd\":\"video\"}"}
                           : std::string{"{\"event\":\"err\",\"cmd\":\"video\"}"};
            }
            return std::nullopt;
        });
    }

    widget.show();
    int outcome = app.exec();
    receiver_timer.stop();
    profile_timer.stop();
    apply_timer.stop();
    pump_timer.stop();
    // Retire upload frames and keep the watchdog active through native detach
    // before the (up to ~1 s) controller shutdown.
    widget.stop_gpu_upload();
    // Stopping it returned, so Qt and GL are not wedged: a fault fallback
    // armed earlier must not cut the rest of the teardown short.
    aa::display::cancel_render_fault_exit();
    if (controller.has_value()) {
        // Totals coalesced by the rate limit must not die with the session.
        for (auto& line : decode_loss.observe(controller->decode_report(),
                                              std::chrono::steady_clock::now(), true)) {
            static_cast<void>(telemetry.enqueue(std::move(line)));
        }
        controller->shutdown();
        controller.reset();
    }
#ifdef AA_DISPLAY_ZERO_COPY
    // Decode owners still tearing down after close() (bounded by §9). One
    // still running, or a restart the renderer or decoder owes, is not a clean
    // shutdown.
    if (zero_copy || managed_zero_copy) {
        outcome = aa::display::zero_copy_verdict(outcome, *aa::consumer::gpu::GpuPathState::process(), *producers,
                                                 telemetry, std::chrono::milliseconds{1500});
    }
#endif
    producers->disable();
    widget.set_telemetry_writer(nullptr);
    errors->attach(nullptr);
    return aa::display::shutdown::finish(outcome, diagnostics, telemetry,
                                         [&annotate_diagnostic](std::string line) {
                                             annotate_diagnostic(line);
                                             std::fputs(line.c_str(), stderr);
                                         });
}

int main(int argc, char** argv) {
    if (!aa::config::standalone_start(argc, argv, nullptr)) return 2;
    // Before any GStreamer/NVIDIA probe: JSON moves to a private descriptor and
    // fd 1 becomes /dev/null; the run ends with _Exit (tools/json_stdout.hpp).
    aa::tools::StdoutIsolation isolation;
    if (!isolation.ok()) {
        isolation.report_failure("aa-dummy-display");
        aa::tools::StdoutIsolation::end_process(aa::tools::kStdoutIsolationFailed);
    }
    aa::tools::StdoutIsolation::end_process(display_main(argc, argv));
}
