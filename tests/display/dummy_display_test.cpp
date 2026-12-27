// SPDX-License-Identifier: GPL-3.0-or-later
// Task 24 dummy display contract suite: the Qt 6 dummy display as an
// authorized test consumer over the REAL task-21 D-Bus contract (live service
// export with REAL declared signals and idle owner cleanup), replay-fixture
// render through the task-22 video channel and task-23 decode helper,
// task-26-shaped input normalization at the display seam, the TEST-ONLY
// autostart gate, and the receiver-absent failure state (nothing started).
//
// Determinism: the replay path feeds the checked-in AUD-delimited Baseline
// fixture (90 access units, 1280x720@30) with fixed monotonic timestamps;
// assertions are frame counts, dimensions, metadata carry-through and state
// transitions - never screenshot pixels beyond a smoke render check.
#include <aa/consumer/DecodeTelemetry.hpp>
#include <aa/consumer/UploadFrame.hpp>
#include <aa/display/Display.hpp>
#include <aa/display/TelemetryWriter.hpp>
#include <aa/ipc/ControlBusService.hpp>
#include <aa/ipc/Contract.hpp>
#include <aa/ipc/IdrRecovery.hpp>
#include <aa/ipc/InputChannel.hpp>
#include <aa/ipc/InputSocket.hpp>
#include <aa/config/VideoProfiles.hpp>
#include <aa/ipc/VideoSettings.hpp>
#include <aa/ipc/VideoTelemetry.hpp>

#include "ProjectionWidget.hpp"

#include "../../src/ipc/dbus_adapter/BusConnection.hpp"
#include "../../tools/dummy-display/automatic_video.hpp"
#include "../../tools/dummy-display/content_pane.hpp"
#include "../../src/display/I420ToRgb32.hpp"
#include "../../tools/dummy-display/decode_loss.hpp"
#include "../../tools/dummy-display/pump_timer.hpp"
#include "../../tools/dummy-display/render_fault_exit.hpp"
#include "qt_adapter/UploadNode.hpp"
#include "../../tools/dummy-display/shutdown_outcome.hpp"
#include "../../tools/dummy-display/test_control.hpp"
#include "../../tools/dummy-display/test_location.hpp"
#include "../../tools/dummy-display/update_pickup.hpp"
#include "../../tools/dummy-display/video_path_report.hpp"
#include "../../tools/dummy-display/choice_dialog.hpp"

#include <QApplication>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QKeyEvent>
#include <QListView>
#include <QPushButton>
#include <QMouseEvent>
#include <QProcess>
#include <QQuickWindow>

#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iterator>
#include <fstream>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <regex>
#include <string>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include <gtest/gtest.h>
#include <gtest/gtest-spi.h>

namespace {

using namespace aa::display;
using aa::core::Milliseconds;
using aa::ErrorCode;
using aa::ipc::BusName;
using aa::ipc::ControlBusClient;
using aa::ipc::ProjectionState;
using aa::ipc::Viewport;
using aa::protocol::VideoProfile;

constexpr VideoProfile kCaps{1280, 720, 30};
constexpr std::uint64_t kTimestampBaseNs = 5'000'000'000ULL;
constexpr std::uint64_t kFramePeriodNs = 33'333'333ULL;

// The QApplication is deliberately leaked (never destroyed): Qt 6's input
// device singletons outlive it and crash in their destructors when it is a
// function-local static destroyed by the exit handlers (the standard Qt/gtest
// teardown-order workaround).
QApplication* qt_app() {
    static int argc = 1;
    static char name[] = "aa_dummy_display_test";
    static char* argv[] = {name, nullptr};
    static QApplication* app = new QApplication(argc, argv);
    return app;
}

std::string fixture_path() { return std::string{AA_DISPLAY_FIXTURE}; }

std::vector<std::uint8_t> read_file(const std::string& path) {
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    if (!input.is_open()) {
        return {};
    }
    const auto size = input.tellg();
    if (size <= 0) {
        return {};
    }
    input.seekg(0);
    std::vector<std::uint8_t> data(static_cast<std::size_t>(size));
    if (!input.read(reinterpret_cast<char*>(data.data()), size)) {
        return {};
    }
    return data;
}

struct AnnexBUnit final {
    std::vector<std::uint8_t> data{};
    bool idr{false};
};

// Access-unit split with the exact acceptance rules of tools/aa-decode-probe
// (the same copy the consumer_decode suite feeds), so the replay stream here
// matches the established fixture grammar.
std::vector<AnnexBUnit> parse_annexb_units(const std::vector<std::uint8_t>& stream) {
    std::vector<AnnexBUnit> units;
    std::vector<std::size_t> starts;
    for (std::size_t i = 0; i + 3 < stream.size(); ++i) {
        if (stream[i] == 0 && stream[i + 1] == 0) {
            if (stream[i + 2] == 1) {
                starts.push_back(i);
                i += 2;
            } else if (stream[i + 2] == 0 && i + 3 < stream.size() && stream[i + 3] == 1) {
                starts.push_back(i);
                i += 3;
            }
        }
    }
    if (starts.empty()) {
        return units;
    }
    std::vector<std::uint8_t> current;
    bool current_has_idr = false;
    bool au_has_slice = false;
    bool has_aud = false;
    for (std::size_t idx = 0; idx < starts.size(); ++idx) {
        const std::size_t start = starts[idx];
        const std::size_t end = (idx + 1 < starts.size()) ? starts[idx + 1] : stream.size();
        const std::size_t nal_offset = start + (stream[start + 2] == 1 ? 3 : 4);
        if (nal_offset >= stream.size()) {
            continue;
        }
        const std::uint8_t nal_type = static_cast<std::uint8_t>(stream[nal_offset] & 0x1F);
        if (nal_type == 9) {
            has_aud = true;
        }
        if ((nal_type == 1 || nal_type == 5) && !has_aud) {
            return {};
        }
        if (nal_type == 9 || ((nal_type == 7 || nal_type == 8) && au_has_slice)) {
            if (au_has_slice) {
                units.push_back({std::move(current), current_has_idr});
                current.clear();
                current_has_idr = false;
                au_has_slice = false;
            }
        }
        current.insert(current.end(), stream.begin() + static_cast<std::ptrdiff_t>(start),
                       stream.begin() + static_cast<std::ptrdiff_t>(end));
        if (nal_type == 5) {
            current_has_idr = true;
            au_has_slice = true;
        } else if (nal_type == 1) {
            au_has_slice = true;
        }
    }
    if (au_has_slice) {
        units.push_back({std::move(current), current_has_idr});
    }
    return units;
}

class CountingInputSink final : public InputSink {
public:
    void on_input(const InputEvent& event) override { events.push_back(event); }
    std::vector<InputEvent> events{};
};

// #186: what the display contributes to `automatic` video.
TEST(DummyDisplayContractControl, AutomaticVideoFitsThePanelAndTheSoftwareDecoder) {
    constexpr aa::ipc::Viewport kBaseline{1280, 720, 160};
    const auto reported = [&](int width, int height) {
        const auto viewport = aa::display::offer_viewport(kBaseline, QSize{width, height});
        EXPECT_EQ(viewport.dpi, 160U);
        return QSize{static_cast<int>(viewport.width), static_cast<int>(viewport.height)};
    };
    EXPECT_EQ(reported(1920, 1080), (QSize{1920, 1080}));
    EXPECT_EQ(reported(2560, 1440), (QSize{2560, 1440}));
    EXPECT_EQ(reported(10000, 9000), (QSize{8192, 8192}));
    for (const auto small : {QSize{1919, 1080}, QSize{1920, 1079}, QSize{800, 480}, QSize{0, 0}}) {
        EXPECT_EQ(reported(small.width(), small.height()), (QSize{1280, 720}));
    }
    using aa::protocol::VideoProfile;
    EXPECT_FALSE(aa::display::exceeds_software_baseline(aa::config::kFallbackVideoProfile));
    EXPECT_FALSE(aa::display::exceeds_software_baseline(VideoProfile{800, 480, 30}));
    EXPECT_TRUE(aa::display::exceeds_software_baseline(aa::config::kZeroCopyVideoProfile));
    EXPECT_TRUE(aa::display::exceeds_software_baseline(VideoProfile{1280, 720, 60}));
    EXPECT_TRUE(aa::display::exceeds_software_baseline(VideoProfile{1920, 1080, 30}));
}

TEST(DummyDisplayContractRender, PaintCompletionRetainsCorrelationAndIgnoresRepaints) {
    // Given two queued frames; only the newest can actually be painted.
    static_cast<void>(qt_app());
    CountingInputSink input;
    aa::display::qt_adapter::ProjectionWidget widget(input, VideoProfile{2, 2, 30});
    aa::consumer::DecodedFrame frame{7, 4, 123456, 2, 2, {80, 80, 80, 80, 128, 128}};
    testing::internal::CaptureStdout();
    widget.on_frame(frame);
    frame.frame = 8;
    frame.timestamp_ns = 234567;
    widget.on_frame(frame);
    const auto before = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    // When painting the queued frame twice (the second is a repaint, not progress).
    static_cast<void>(widget.grab());
    static_cast<void>(widget.grab());
    const auto after = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    const auto output = testing::internal::GetCapturedStdout();
    std::smatch match;
    ASSERT_TRUE(std::regex_search(output, match, std::regex{
        "\"event\":\"video_presented\",\"frame\":8,\"scheduled_ns\":234567,"
        "\"completed_ns\":([0-9]+)"})) << output;
    // Then completion is stamped during paint, exactly once, with retained metadata.
    EXPECT_GE(std::stoll(match[1].str()), before);
    EXPECT_LE(std::stoll(match[1].str()), after);
    EXPECT_EQ(output.find("video_presented", output.find("video_presented") + 1),
              std::string::npos);
}

TEST(DummyDisplayContractRender, PacingLogRecordsExactlyOneOutcomePerFrame) {
    // #85 PR 7 (§12): with the opt-in pacing log, every frame the widget is
    // given ends in exactly one outcome in that file, tied to the widget's own
    // pending frame; stdout gets nothing new.
    static_cast<void>(qt_app());
    CountingInputSink input;
    aa::display::qt_adapter::ProjectionWidget widget(input, VideoProfile{2, 2, 30});
    const auto path = testing::TempDir() + "display_pacing.jsonl";
    testing::internal::CaptureStdout();
    {
        std::shared_ptr<aa::display::qt_adapter::ProjectionWidget::PacingLog> log =
            aa::display::qt_adapter::ProjectionWidget::PacingLog::open(path, aa::display::PresentationPacing::json);
        ASSERT_TRUE(log);
        widget.set_pacing_log(log);
        widget.on_video_stream(1);
        aa::consumer::DecodedFrame frame{7, 4, 1'000'000, 2, 2, {80, 80, 80, 80, 128, 128}};
        widget.on_frame(frame);
        frame.frame = 8;
        frame.timestamp_ns = 18'446'744'073'709'551'615ULL; // carried unchanged
        widget.on_frame(frame);
        static_cast<void>(widget.grab());
        static_cast<void>(widget.grab()); // a redraw: no second outcome
        // Profile reopen while frame 10 is pending: the widget still paints it.
        frame.frame = 10;
        frame.timestamp_ns = 3'000'000;
        widget.on_frame(frame);
        widget.on_video_stream(2);
        static_cast<void>(widget.grab());
        // Stop after an offer, before paint.
        frame.frame = 11;
        frame.timestamp_ns = 4'000'000;
        widget.on_frame(frame);
        widget.set_status(aa::display::DisplayState::idle);
        widget.set_pacing_log(nullptr);
        log.reset(); // drains and ends the file
    }
    const auto output = testing::internal::GetCapturedStdout();
    std::ifstream in(path);
    const std::string text{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    EXPECT_EQ(output.find("video_outcome"), std::string::npos) << output;
    const auto count = [&](const std::string& needle) {
        std::size_t n = 0;
        for (auto at = text.find(needle); at != std::string::npos; at = text.find(needle, at + 1)) { ++n; }
        return n;
    };
    EXPECT_EQ(count("\"event\":\"video_outcome\""), 4U) << text;
    EXPECT_EQ(count("\"frame\":7,"), 1U) << text;
    EXPECT_EQ(count("\"frame\":10,"), 1U) << text;
    EXPECT_TRUE(std::regex_search(text, std::regex{
        "\\{\"event\":\"video_outcome\",\"kind\":\"superseded\",\"frame\":7,\"timestamp_ns\":1000000,"
        "\"generation\":1,\"offered_ns\":[0-9]+,\"at_ns\":[0-9]+,\"by_frame\":8,"
        "\"by_timestamp_ns\":18446744073709551615,"})) << text;
    EXPECT_NE(text.find("{\"event\":\"video_outcome\",\"kind\":\"presented\",\"frame\":8,"
                        "\"timestamp_ns\":18446744073709551615,\"generation\":1,"), std::string::npos) << text;
    EXPECT_NE(text.find("{\"event\":\"video_outcome\",\"kind\":\"presented\",\"frame\":10,"
                        "\"timestamp_ns\":3000000,\"generation\":1,"), std::string::npos) << text;
    EXPECT_NE(text.find("{\"event\":\"video_outcome\",\"kind\":\"discarded\",\"frame\":11,"
                        "\"timestamp_ns\":4000000,\"generation\":2,"), std::string::npos) << text;
    EXPECT_NE(text.find("{\"event\":\"pacing_log_end\",\"dropped\":0,\"io_errors\":0}\n"), std::string::npos) << text;
}

TEST(DummyDisplayContractRender, PendingFrameIsRecordedWhenTheWidgetIsDestroyed) {
    // SIGTERM/quit: the event loop ends, the controller shuts down (a stream
    // generation change, which keeps the pending frame), and the widget is
    // destroyed with a frame it never painted. That frame still ends in the
    // file, as discarded, before pacing_log_end.
    static_cast<void>(qt_app());
    CountingInputSink input;
    const auto path = testing::TempDir() + "display_pacing_shutdown.jsonl";
    {
        auto widget = std::make_unique<aa::display::qt_adapter::ProjectionWidget>(input, VideoProfile{2, 2, 30});
        widget->set_pacing_log(
            aa::display::qt_adapter::ProjectionWidget::PacingLog::open(path, aa::display::PresentationPacing::json));
        widget->on_video_stream(1);
        aa::consumer::DecodedFrame frame{21, 4, 5'000'000, 2, 2, {80, 80, 80, 80, 128, 128}};
        widget->on_frame(frame);
        widget->on_video_stream(0); // controller->shutdown()
        widget.reset();             // no paint, no status change
    }
    std::ifstream in(path);
    const std::string text{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    EXPECT_TRUE(std::regex_match(text, std::regex{
        "\\{\"event\":\"video_outcome\",\"kind\":\"discarded\",\"frame\":21,\"timestamp_ns\":5000000,"
        "\"generation\":1,[^\n]*\\}\n"
        "\\{\"event\":\"pacing_log_end\",\"dropped\":0,\"io_errors\":0\\}\n"})) << text;
}

TEST(DummyDisplayContractRender, WithoutAPacingLogStdoutIsUnchanged) {
    // Off (the default): the same calls write exactly what main wrote: the
    // painted frame's video_presented and nothing else.
    static_cast<void>(qt_app());
    CountingInputSink input;
    aa::display::qt_adapter::ProjectionWidget widget(input, VideoProfile{2, 2, 30});
    aa::consumer::DecodedFrame frame{7, 4, 1'000'000, 2, 2, {80, 80, 80, 80, 128, 128}};
    testing::internal::CaptureStdout();
    widget.on_video_stream(1);
    widget.on_frame(frame);
    frame.frame = 8;
    widget.on_frame(frame);
    static_cast<void>(widget.grab());
    frame.frame = 9;
    widget.on_frame(frame);
    widget.on_video_stream(2);
    widget.set_status(aa::display::DisplayState::idle);
    const auto output = testing::internal::GetCapturedStdout();
    EXPECT_TRUE(std::regex_match(output, std::regex{
        "\\{\"event\":\"video_presented\",\"frame\":8,\"scheduled_ns\":1000000,\"completed_ns\":[0-9]+,"
        "\"count\":1\\}\n"})) << output;
}

// #282: --video-path=gpu_upload records the same pacing outcomes as the CPU
// path, from the upload scene's own reports. Needs a GL-capable X server
// (ctest dummy_display_gpu_upload_pacing[_threaded] run these under xvfb-run).
class GpuUploadHarness final {
    // Declared before `widget`, so they outlive it even if a fatal assertion
    // skips stop(): the widget's observer and exit callback use them.
    CountingInputSink input_;
    std::mutex mutex_;
    std::vector<std::string> lines_;
    std::unique_ptr<TelemetryWriter> writer_;
    std::shared_ptr<aa::consumer::UploadFrame> pixels_{std::make_shared<aa::consumer::UploadFrame>()};
    std::string fault_;

public:
    std::atomic<bool> faulted{};
    unsigned warmups{};
    std::unique_ptr<qt_adapter::ProjectionWidget> widget;

    ~GpuUploadHarness() {
        if (widget) { static_cast<void>(stop()); }
    }
    GpuUploadHarness(const GpuUploadHarness&) = delete;
    GpuUploadHarness& operator=(const GpuUploadHarness&) = delete;

    // restart_fallback: as tools/dummy-display/main.cpp, a render fault goes
    // through exit_on_render_fault, and telemetry is echoed to stdout as the
    // writer drains it (a child process's parent reads it).
    explicit GpuUploadHarness(const std::shared_ptr<qt_adapter::ProjectionWidget::PacingLog>& log,
                              bool restart_fallback = false) {
        static_cast<void>(qt_app());
        ::unsetenv("AA_DISPLAY_PACING_LOG");
        writer_ = std::make_unique<TelemetryWriter>([this, restart_fallback](const std::string& line) {
            if (restart_fallback) {
                std::fputs((line + "\n").c_str(), stdout);
                std::fflush(stdout);
            }
            const std::lock_guard lock(mutex_);
            lines_.push_back(line);
            return true;
        });
        widget = std::make_unique<qt_adapter::ProjectionWidget>(input_, VideoProfile{4, 4, 30});
        if (log) { widget->set_pacing_log(log); }
        widget->enable_gpu_upload(*writer_, [this, restart_fallback](std::string_view code, std::string_view cause) {
            {
                const std::lock_guard lock(mutex_);
                fault_ = std::string(code) + "/" + std::string(cause);
            }
            faulted = true;
            if (!restart_fallback) { return; }
            exit_on_render_fault(*writer_, code, cause, [] {
                QMetaObject::invokeMethod(qApp, [] { QApplication::exit(kRestartRequiredExit); },
                                          Qt::QueuedConnection);
            });
        });
        widget->on_video_stream(1);
        widget->set_status(DisplayState::projecting);
        widget->show();
        pixels_->planes = {{{0, 4}, {16, 2}, {20, 2}}};
        pixels_->bytes.resize(24, 128);
    }

    // Times out after limit_ms; always pumps once more after.
    template <class Done>
    bool pump_until(Done done, qint64 limit_ms = 5000) {
        QElapsedTimer timer;
        timer.start();
        while (!done() && timer.elapsed() < limit_ms) {
            QApplication::processEvents();
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        QApplication::processEvents();
        return done();
    }

    std::size_t telemetry_count(const std::string& prefix) {
        const std::lock_guard lock(mutex_);
        return static_cast<std::size_t>(std::count_if(lines_.begin(), lines_.end(),
            [&](const std::string& line) { return line.rfind(prefix, 0) == 0; }));
    }
    // For failure messages: the fault, if any, and a frame's telemetry.
    std::string describe(std::uint64_t frame) {
        const std::lock_guard lock(mutex_);
        std::string text = "fault: " + (fault_.empty() ? std::string{"none"} : fault_) + "\n";
        const auto tag = "\"frame\":" + std::to_string(frame) + ",";
        for (const auto& line : lines_) {
            if (line.find(tag) != std::string::npos) { text += line + "\n"; }
        }
        return text;
    }
    bool presented(std::uint64_t frame) {
        return telemetry_count("{\"event\":\"video_presented\",\"frame\":" + std::to_string(frame) + ",") != 0;
    }

    void publish(std::uint64_t id, std::uint64_t timestamp_ns = 0, std::uint16_t width = 4) {
        aa::consumer::DecodedFrame frame;
        frame.width = width;
        frame.height = 4;
        frame.upload = pixels_;
        frame.frame = id;
        frame.timestamp_ns = timestamp_ns ? timestamp_ns : id * 1'000'000;
        widget->on_frame(frame);
    }

    // Until the window is exposed, frames are disposed of (hidden).
    void warm_up() {
        std::uint64_t id = 1000;
        while (!faulted && warmups < 200) {
            publish(++id);
            ++warmups;
            if (pump_until([&] { return presented(id); }, 50)) { return; }
        }
        ADD_FAILURE() << "upload scene never presented";
    }

    // As tools/dummy-display/main.cpp: stop_gpu_upload, then destruction.
    // direct = false skips stop_gpu_upload: the destructor alone.
    std::vector<std::string> stop(bool direct = false) {
        if (widget && !direct) { widget->stop_gpu_upload(); }
        widget.reset();
        QApplication::processEvents();
        static_cast<void>(writer_->close());
        const std::lock_guard lock(mutex_);
        return lines_;
    }
};

std::string read_text(const std::string& path) {
    std::ifstream in(path);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

std::size_t count_of(const std::string& text, const std::string& needle) {
    std::size_t n = 0;
    for (auto at = text.find(needle); at != std::string::npos; at = text.find(needle, at + 1)) { ++n; }
    return n;
}

// Every outcome is well formed: drawn, replaced or dropped no earlier than it
// was offered, and owed no later.
void expect_well_formed_outcomes(const std::string& text) {
    const std::regex outcome{"\"offered_ns\":([0-9]+),\"at_ns\":([0-9]+),[^\n]*\"owed_since_ns\":([0-9]+),"};
    std::size_t checked = 0;
    for (std::sregex_iterator it(text.begin(), text.end(), outcome), end; it != end; ++it) {
        const auto offered = std::stoll((*it)[1].str());
        EXPECT_GE(std::stoll((*it)[2].str()), offered) << it->str();
        EXPECT_LE(std::stoll((*it)[3].str()), offered) << it->str();
        ++checked;
    }
    EXPECT_EQ(checked, count_of(text, "\"event\":\"video_outcome\""));
}

std::shared_ptr<qt_adapter::ProjectionWidget::PacingLog> open_pacing_log(const std::string& path) {
    return qt_adapter::ProjectionWidget::PacingLog::open(path, PresentationPacing::json);
}

TEST(GpuUploadPacing, EveryPublishedFrameGetsOneOutcomeFromTheUploadScene) {
    const auto path = testing::TempDir() + "display_gpu_upload_pacing.jsonl";
    std::vector<std::string> telemetry;
    unsigned warmups = 0;
    testing::internal::CaptureStdout();
    {
        auto log = open_pacing_log(path);
        ASSERT_TRUE(log);
        GpuUploadHarness h(log);
        h.warm_up();
        h.publish(1);
        EXPECT_TRUE(h.pump_until([&] { return h.presented(1); }));
        h.publish(2); // replaced in the mailbox before any pass (basic loop)
        h.publish(3);
        EXPECT_TRUE(h.pump_until([&] { return h.presented(3); }));
        h.publish(4); // pending at teardown
        ASSERT_FALSE(h.faulted);
        warmups = h.warmups;
        telemetry = h.stop();
    } // drains and ends the file
    const auto stdout_text = testing::internal::GetCapturedStdout();
    const auto text = read_text(path);
    EXPECT_EQ(count_of(text, "\"event\":\"video_outcome\""), 4U + warmups) << text;
    for (const char* id : {"1", "2", "3", "4"}) {
        EXPECT_EQ(count_of(text, std::string{"\"frame\":"} + id + ","), 1U) << id << "\n" << text;
    }
    EXPECT_NE(text.find("{\"event\":\"video_outcome\",\"kind\":\"presented\",\"frame\":1,"
                        "\"timestamp_ns\":1000000,\"generation\":1,"), std::string::npos) << text;
    EXPECT_TRUE(std::regex_search(text, std::regex{
        "\\{\"event\":\"video_outcome\",\"kind\":\"superseded\",\"frame\":2,\"timestamp_ns\":2000000,"
        "\"generation\":1,\"offered_ns\":[0-9]+,\"at_ns\":[0-9]+,\"by_frame\":3,\"by_timestamp_ns\":3000000,"}))
        << text;
    EXPECT_NE(text.find("{\"event\":\"video_outcome\",\"kind\":\"presented\",\"frame\":3,"
                        "\"timestamp_ns\":3000000,\"generation\":1,"), std::string::npos) << text;
    EXPECT_NE(text.find("{\"event\":\"video_outcome\",\"kind\":\"discarded\",\"frame\":4,"
                        "\"timestamp_ns\":4000000,\"generation\":1,"), std::string::npos) << text;
    EXPECT_NE(text.find("{\"event\":\"pacing_log_end\",\"dropped\":0,\"io_errors\":0}\n"), std::string::npos) << text;
    expect_well_formed_outcomes(text);
    // Nothing goes to stdout or the telemetry stream.
    EXPECT_TRUE(stdout_text.empty()) << stdout_text;
    for (const auto& line : telemetry) { EXPECT_EQ(line.find("video_outcome"), std::string::npos) << line; }
}

TEST(GpuUploadPacing, WithoutAPacingLogThereAreNoRecordsAndTelemetryIsTheSame) {
    std::vector<std::string> telemetry;
    testing::internal::CaptureStdout();
    {
        GpuUploadHarness h(nullptr);
        h.warm_up();
        h.publish(1);
        EXPECT_TRUE(h.pump_until([&] { return h.presented(1); }));
        h.publish(2);
        h.publish(3);
        EXPECT_TRUE(h.pump_until([&] { return h.presented(3); }));
        h.publish(4);
        ASSERT_FALSE(h.faulted);
        telemetry = h.stop();
    }
    const auto stdout_text = testing::internal::GetCapturedStdout();
    EXPECT_TRUE(stdout_text.empty()) << stdout_text;
    const auto has = [&](const std::string& prefix) {
        return std::any_of(telemetry.begin(), telemetry.end(),
                           [&](const std::string& line) { return line.rfind(prefix, 0) == 0; });
    };
    EXPECT_TRUE(has("{\"event\":\"video_presented\",\"frame\":1,"));
    EXPECT_TRUE(has("{\"event\":\"video_upload_disposition\",\"frame\":2,"));
    EXPECT_TRUE(has("{\"event\":\"video_presented\",\"frame\":3,"));
    for (const auto& line : telemetry) { EXPECT_EQ(line.find("video_outcome"), std::string::npos) << line; }
}

TEST(GpuUploadPacing, DirectDestructionReportsDrawnFramesBeforeEndingTheRest) {
    // Review: the destructor stops the upload scene first, so a frame it drew
    // is written as presented; only an unreported one ends as discarded.
    const auto path = testing::TempDir() + "display_gpu_upload_pacing_direct.jsonl";
    unsigned warmups = 0;
    {
        auto log = open_pacing_log(path);
        ASSERT_TRUE(log);
        GpuUploadHarness h(log);
        h.warm_up();
        h.publish(1);
        EXPECT_TRUE(h.pump_until([&] { return h.presented(1); }));
        h.publish(2); // still in the mailbox
        ASSERT_FALSE(h.faulted);
        warmups = h.warmups;
        static_cast<void>(h.stop(true));
    }
    const auto text = read_text(path);
    EXPECT_EQ(count_of(text, "\"event\":\"video_outcome\""), 2U + warmups) << text;
    EXPECT_NE(text.find("{\"event\":\"video_outcome\",\"kind\":\"presented\",\"frame\":1,"), std::string::npos) << text;
    EXPECT_NE(text.find("{\"event\":\"video_outcome\",\"kind\":\"discarded\",\"frame\":2,"), std::string::npos) << text;
    EXPECT_NE(text.find("{\"event\":\"pacing_log_end\",\"dropped\":0,\"io_errors\":0}\n"), std::string::npos) << text;
    expect_well_formed_outcomes(text);
}

// Threaded render loop (ctest dummy_display_gpu_upload_pacing_threaded): the
// scene reports from its own thread while the GUI thread runs on.
TEST(GpuUploadPacingThreaded, ReportsCrossingALogSwapStayInTheirOwnPublication) {
    // Review P3: publish frame 5, swap the log while its report may still be
    // on its way, publish the same AU id and timestamp again.
    const auto path_a = testing::TempDir() + "display_gpu_upload_pacing_a.jsonl";
    const auto path_b = testing::TempDir() + "display_gpu_upload_pacing_b.jsonl";
    unsigned warmups = 0;
    {
        auto log_a = open_pacing_log(path_a);
        auto log_b = open_pacing_log(path_b);
        ASSERT_TRUE(log_a && log_b);
        GpuUploadHarness h(log_a);
        h.warm_up();
        h.publish(5, 5'000'000);
        QApplication::processEvents(); // let the render thread take it
        h.widget->set_pacing_log(log_b);
        log_a.reset();
        h.publish(5, 5'000'000);
        h.publish(6);
        EXPECT_TRUE(h.pump_until([&] { return h.presented(6); }));
        h.publish(7); // may still be in the scene at teardown
        ASSERT_FALSE(h.faulted);
        warmups = h.warmups;
        static_cast<void>(h.stop());
    }
    const auto a = read_text(path_a);
    const auto b = read_text(path_b);
    EXPECT_EQ(count_of(a, "\"event\":\"video_outcome\""), warmups + 1U) << a;
    EXPECT_EQ(count_of(a, "\"frame\":5,"), 1U) << a;
    EXPECT_EQ(count_of(b, "\"event\":\"video_outcome\""), 3U) << b;
    EXPECT_EQ(count_of(b, "\"frame\":5,"), 1U) << b;
    EXPECT_NE(b.find("{\"event\":\"video_outcome\",\"kind\":\"presented\",\"frame\":6,"), std::string::npos) << b;
    expect_well_formed_outcomes(a);
    expect_well_formed_outcomes(b);
    EXPECT_NE(a.find("{\"event\":\"pacing_log_end\",\"dropped\":0,\"io_errors\":0}\n"), std::string::npos) << a;
    EXPECT_NE(b.find("{\"event\":\"pacing_log_end\",\"dropped\":0,\"io_errors\":0}\n"), std::string::npos) << b;
}

// #290: holds the render thread at the start of the first pass synchronized
// after arm() (Qt's own render-thread signals) until release(), so a test
// orders GUI-thread work against the render side without sleeps. While it
// holds, the GUI thread must not process events (a sync would wait on the
// render thread); the guard only turns a broken test into a failure.
// hold_watchdog_free() is the on_reached for an upload widget: the held
// render thread reports progress, so the hold may outlast the watchdog's
// 500 ms render deadline (tests hold longer than that on purpose).
class RenderBarrier final {
    struct State final {
        std::atomic<bool> armed{};
        std::atomic<bool> synced{};
        std::promise<void> reached;
        std::promise<void> go;
        std::shared_future<void> released{go.get_future().share()};
        std::atomic<bool> guard_expired{};
    };
    std::shared_ptr<State> state_{std::make_shared<State>()};
    std::future<void> reached_{state_->reached.get_future()};
    QMetaObject::Connection synced_;
    QMetaObject::Connection rendering_;
    bool released_{};

public:
    // on_reached runs on the render thread when it is held, before the GUI
    // thread is told.
    RenderBarrier(QQuickWindow* window, std::function<void()> on_reached) {
        synced_ = QObject::connect(window, &QQuickWindow::afterSynchronizing, window, [state = state_] {
            if (state->armed.exchange(false)) { state->synced = true; }
        }, Qt::DirectConnection);
        rendering_ = QObject::connect(window, &QQuickWindow::beforeRendering, window,
                                      [state = state_, on_reached = std::move(on_reached)] {
            if (!state->synced.exchange(false)) { return; }
            if (on_reached) { on_reached(); }
            state->reached.set_value();
            if (state->released.wait_for(std::chrono::seconds(10)) != std::future_status::ready) {
                state->guard_expired = true;
            }
        }, Qt::DirectConnection);
    }
    ~RenderBarrier() {
        release();
        QObject::disconnect(synced_);
        QObject::disconnect(rendering_);
    }
    RenderBarrier(const RenderBarrier&) = delete;
    RenderBarrier& operator=(const RenderBarrier&) = delete;

    // Before the publication whose pass should be held.
    void arm() { state_->armed = true; }
    // Pumps the GUI thread until the render thread holds; stops pumping then.
    bool wait_reached(qint64 limit_ms = 5000) {
        QElapsedTimer timer;
        timer.start();
        while (reached_.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready &&
               timer.elapsed() < limit_ms) {
            QApplication::processEvents();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return reached_.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready;
    }
    void release() {
        if (!std::exchange(released_, true)) { state_->go.set_value(); }
    }
    [[nodiscard]] bool guard_expired() const { return state_->guard_expired.load(); }
};

std::function<void()> hold_watchdog_free(qt_adapter::ProjectionWidget& widget) {
    return [scene = qt_adapter::ProjectionWidgetTestAccess::upload_scene(widget)] {
        if (scene) { quick_video::UploadSceneTestAccess::acknowledge_progress(*scene); }
    };
}

// Longer than the watchdog's render deadline (500 ms).
constexpr auto kPastWatchdogDeadline = std::chrono::milliseconds(650);

TEST(GpuUploadPacingThreaded, AStaleRenderReportAcrossALogSwapIsIgnoredNotCounted) {
    // #290 item 4: the render thread has taken frame 5 but not reported it
    // when the GUI thread swaps the log. Log A ends 5 as discarded; the late
    // report reaches log B, which never saw that publication, so it is
    // ignored there - not written, and not counted as lost.
    const auto path_a = testing::TempDir() + "display_gpu_upload_pacing_stale_a.jsonl";
    const auto path_b = testing::TempDir() + "display_gpu_upload_pacing_stale_b.jsonl";
    unsigned warmups = 0;
    {
        auto log_a = open_pacing_log(path_a);
        auto log_b = open_pacing_log(path_b);
        ASSERT_TRUE(log_a && log_b);
        GpuUploadHarness h(log_a);
        h.warm_up();
        auto* window = qt_adapter::ProjectionWidgetTestAccess::upload_window(*h.widget);
        ASSERT_NE(window, nullptr);
        RenderBarrier barrier(window, hold_watchdog_free(*h.widget));
        barrier.arm();
        h.publish(5);
        ASSERT_TRUE(barrier.wait_reached()) << h.describe(5);
        EXPECT_FALSE(h.presented(5));
        h.widget->set_pacing_log(log_b); // no events processed while held
        log_a.reset();
        std::this_thread::sleep_for(kPastWatchdogDeadline); // the hold is not wall-clock bound
        barrier.release();
        // The observer pushes the report before the telemetry line.
        ASSERT_TRUE(h.pump_until([&] { return h.presented(5); })) << h.describe(5);
        h.publish(6); // drains the stale report into log B first
        ASSERT_TRUE(h.pump_until([&] { return h.presented(6); })) << h.describe(6);
        EXPECT_FALSE(barrier.guard_expired());
        ASSERT_FALSE(h.faulted) << h.describe(5);
        warmups = h.warmups;
        static_cast<void>(h.stop());
    }
    const auto a = read_text(path_a);
    const auto b = read_text(path_b);
    EXPECT_EQ(count_of(a, "\"event\":\"video_outcome\""), warmups + 1U) << a;
    EXPECT_EQ(count_of(a, "\"frame\":5,"), 1U) << a;
    EXPECT_NE(a.find("{\"event\":\"video_outcome\",\"kind\":\"discarded\",\"frame\":5,"), std::string::npos) << a;
    EXPECT_EQ(count_of(b, "\"event\":\"video_outcome\""), 1U) << b;
    EXPECT_EQ(count_of(b, "\"frame\":5,"), 0U) << b;
    EXPECT_NE(b.find("{\"event\":\"video_outcome\",\"kind\":\"presented\",\"frame\":6,"), std::string::npos) << b;
    expect_well_formed_outcomes(a);
    expect_well_formed_outcomes(b);
    EXPECT_NE(a.find("{\"event\":\"pacing_log_end\",\"dropped\":0,\"io_errors\":0}\n"), std::string::npos) << a;
    EXPECT_NE(b.find("{\"event\":\"pacing_log_end\",\"dropped\":0,\"io_errors\":0}\n"), std::string::npos) << b;
}

TEST(GpuUploadPacingThreaded, ARenderFaultWhileTheGuiHoldsTheUploadLockStillRestarts) {
    // #290 item 4 (review P2-4): the render thread fails an upload while the
    // GUI thread holds the upload stats lock and never runs again. Only the
    // restart fallback (exit_on_render_fault's _exit) can end the process,
    // so the child's exit code and its display_error line are the assertion.
    constexpr auto child_env = "AA_TEST_GPU_UPLOAD_FAULT_UNDER_GUI_LOCK";
    if (qEnvironmentVariableIsSet(child_env)) {
        auto log = open_pacing_log(testing::TempDir() + "display_gpu_upload_pacing_fault.jsonl");
        ASSERT_TRUE(log);
        GpuUploadHarness h(log, true);
        h.warm_up();
        ASSERT_FALSE(h.faulted);
        auto* window = qt_adapter::ProjectionWidgetTestAccess::upload_window(*h.widget);
        ASSERT_NE(window, nullptr);
        RenderBarrier barrier(window, hold_watchdog_free(*h.widget));
        barrier.arm();
        h.publish(9, 0, 3); // odd width: the GL upload fails in this pass
        ASSERT_TRUE(barrier.wait_reached()) << h.describe(9);
        const auto held = qt_adapter::ProjectionWidgetTestAccess::lock_upload_stats(*h.widget);
        std::this_thread::sleep_for(kPastWatchdogDeadline); // the hold is not wall-clock bound
        ASSERT_FALSE(h.faulted) << h.describe(9);
        std::puts("gui_lock_held");
        std::fflush(stdout);
        barrier.release();
        for (;;) { std::this_thread::sleep_for(std::chrono::seconds(10)); }
    }

    static_cast<void>(qt_app()); // applicationFilePath needs the application
    auto env = QProcessEnvironment::systemEnvironment();
    env.insert(child_env, "1");
    QProcess child;
    child.setProcessEnvironment(env);
    child.start(QApplication::applicationFilePath(),
                {"--gtest_filter=GpuUploadPacingThreaded.ARenderFaultWhileTheGuiHoldsTheUploadLockStillRestarts"});
    ASSERT_TRUE(child.waitForStarted());
    QByteArray output;
    QElapsedTimer startup;
    startup.start();
    while (!output.contains("gui_lock_held") && child.state() != QProcess::NotRunning &&
           startup.elapsed() < 15000) {
        child.waitForReadyRead(100);
        output += child.readAllStandardOutput();
    }
    ASSERT_TRUE(output.contains("gui_lock_held")) << output.constData() << child.readAllStandardError().constData();
    // The fallback exits 750 ms after the fault; allow for loaded runners.
    if (child.state() != QProcess::NotRunning && !child.waitForFinished(5000)) {
        child.kill();
        child.waitForFinished();
        FAIL() << "the process did not exit: " << output.constData();
    }
    output += child.readAllStandardOutput();
    EXPECT_EQ(child.exitStatus(), QProcess::NormalExit);
    EXPECT_EQ(child.exitCode(), kRestartRequiredExit) << output.constData();
    EXPECT_EQ(output.count("{\"event\":\"display_error\",\"stage\":\"render\",\"code\":\"restart_required\","
                           "\"cause\":\"gl_upload_failed\"}"), 1) << output.constData();
}

TEST(DummyDisplayContractRender, DecodeLossTelemetryIsCumulativeReasonedAndRateLimited) {
    using Clock = DecodeLossTelemetry::Clock;
    const Clock::time_point t0{std::chrono::seconds{100}};
    DecodeLossTelemetry loss;
    aa::consumer::DecodeReport report;
    EXPECT_TRUE(loss.observe(report, t0).empty());

    report.frames_lost_retention = 90;
    report.awaiting_idr = true;
    auto lines = loss.observe(report, t0);
    ASSERT_EQ(lines.size(), 1U);
    EXPECT_EQ(lines[0], "{\"event\":\"decode_loss\",\"reason\":\"expiry\",\"count\":90,"
                        "\"awaiting_idr\":true}");
    EXPECT_TRUE(loss.observe(report, t0).empty());

    // A further episode inside the one-second window is coalesced, not lost.
    report.frames_lost_retention = 91;
    EXPECT_TRUE(loss.observe(report, t0 + std::chrono::milliseconds{100}).empty());
    report.frames_lost_capacity = 2;
    lines = loss.observe(report, t0 + std::chrono::milliseconds{100});
    ASSERT_EQ(lines.size(), 1U);
    EXPECT_EQ(lines[0], "{\"event\":\"decode_loss\",\"reason\":\"capacity\",\"count\":2,"
                        "\"awaiting_idr\":true}");
    report.frames_lost_eos = 3;
    lines = loss.observe(report, t0 + std::chrono::milliseconds{100});
    ASSERT_EQ(lines.size(), 1U);
    EXPECT_EQ(lines[0], "{\"event\":\"decode_loss\",\"reason\":\"end_of_stream\",\"count\":3,"
                        "\"awaiting_idr\":true}");

    report.frames_lost_retention = 92;
    report.awaiting_idr = false;
    lines = loss.observe(report, t0 + std::chrono::milliseconds{1100});
    ASSERT_EQ(lines.size(), 1U);
    EXPECT_EQ(lines[0], "{\"event\":\"decode_loss\",\"reason\":\"expiry\",\"count\":92,"
                        "\"awaiting_idr\":false}");

    // Lower counters denote a new decode session, not negative loss; its first
    // new episode is immediately visible even within the old rate-limit window.
    EXPECT_TRUE(loss.observe(aa::consumer::DecodeReport{}, t0 + std::chrono::seconds{2}).empty());
    aa::consumer::DecodeReport fresh;
    fresh.frames_lost_capacity = 1;
    lines = loss.observe(fresh, t0 + std::chrono::seconds{2});
    ASSERT_EQ(lines.size(), 1U);
    EXPECT_EQ(lines[0], "{\"event\":\"decode_loss\",\"reason\":\"capacity\",\"count\":1,"
                        "\"awaiting_idr\":false}");

    // A session replaced between two observations (new total below the old
    // one, never seen as zero) is still reported, immediately.
    fresh.frames_lost_capacity = 5;
    EXPECT_EQ(loss.observe(fresh, t0 + std::chrono::seconds{10}).size(), 1U);
    fresh.frames_lost_capacity = 1;
    lines = loss.observe(fresh, t0 + std::chrono::seconds{10});
    ASSERT_EQ(lines.size(), 1U);
    EXPECT_NE(lines[0].find("\"count\":1,"), std::string::npos);

    // A total coalesced by the rate limit is written by the final flush.
    fresh.frames_lost_capacity = 2;
    EXPECT_TRUE(loss.observe(fresh, t0 + std::chrono::seconds{10}).empty());
    lines = loss.observe(fresh, t0 + std::chrono::seconds{10}, true);
    ASSERT_EQ(lines.size(), 1U);
    EXPECT_NE(lines[0].find("\"count\":2,"), std::string::npos);
    EXPECT_TRUE(loss.observe(fresh, t0 + std::chrono::seconds{10}, true).empty());
}

TEST(DummyDisplayContractRender, DecodeLossTelemetryResetsForEqualAndGreaterSessionTotals) {
    using Clock = DecodeLossTelemetry::Clock;
    const Clock::time_point now{std::chrono::seconds{100}};
    DecodeLossTelemetry loss;
    // No zero-valued observation or rate-limit delay between sessions.
    for (const std::uint64_t count : {2U, 2U, 3U}) {
        SCOPED_TRACE(count);
        loss.begin_session();
        aa::consumer::DecodeReport report;
        report.frames_lost_retention = count;
        const auto lines = loss.observe(report, now);
        EXPECT_EQ(lines, (std::vector<std::string>{
            "{\"event\":\"decode_loss\",\"reason\":\"expiry\",\"count\":" +
            std::to_string(count) + ",\"awaiting_idr\":false}"}));
    }
}

TEST(DummyDisplayContractRender, DecodeLossTelemetryFlushesPendingTotalsOnSessionEndAndRestart) {
    using Clock = DecodeLossTelemetry::Clock;
    const Clock::time_point t0{std::chrono::seconds{100}};
    DecodeLossTelemetry loss;

    // Session A emits count 1, then reaches count 2 inside the rate-limit window (suppressed).
    aa::consumer::DecodeReport report_a;
    report_a.frames_lost_retention = 1;
    report_a.awaiting_idr = true;
    ASSERT_EQ(loss.observe(report_a, t0), (std::vector<std::string>{
        "{\"event\":\"decode_loss\",\"reason\":\"expiry\",\"count\":1,\"awaiting_idr\":true}"}));
    report_a.frames_lost_retention = 2;
    report_a.awaiting_idr = false;
    EXPECT_TRUE(loss.observe(report_a, t0 + std::chrono::milliseconds{100}).empty());

    // Session A ends: pending total 2 is emitted once; beginning Session B emits nothing more.
    EXPECT_EQ(loss.end_session(report_a, t0 + std::chrono::milliseconds{200}),
              (std::vector<std::string>{
                  "{\"event\":\"decode_loss\",\"reason\":\"expiry\",\"count\":2,"
                  "\"awaiting_idr\":false}"}));
    EXPECT_TRUE(loss.flush(t0 + std::chrono::milliseconds{250}).empty());
    EXPECT_TRUE(loss.begin_session().empty());

    // Session B starts from zero with no carried-over rate-limit window.
    aa::consumer::DecodeReport report_b;
    report_b.frames_lost_retention = 1;
    EXPECT_EQ(loss.observe(report_b, t0 + std::chrono::milliseconds{300}),
              (std::vector<std::string>{
                  "{\"event\":\"decode_loss\",\"reason\":\"expiry\",\"count\":1,"
                  "\"awaiting_idr\":false}"}));

    // Fallback: if begin_session() runs without a prior teardown flush, it still emits pending
    // totals once before resetting state for the next session.
    EXPECT_TRUE(loss.begin_session().empty());
    const Clock::time_point t1{std::chrono::seconds{200}};
    aa::consumer::DecodeReport report_c;
    report_c.frames_lost_retention = 1;
    ASSERT_EQ(loss.observe(report_c, t1).size(), 1U);
    report_c.frames_lost_retention = 3;
    EXPECT_TRUE(loss.observe(report_c, t1 + std::chrono::milliseconds{100}).empty());
    EXPECT_EQ(loss.begin_session(), (std::vector<std::string>{
        "{\"event\":\"decode_loss\",\"reason\":\"expiry\",\"count\":3,\"awaiting_idr\":false}"}));
    aa::consumer::DecodeReport report_d;
    report_d.frames_lost_retention = 2;
    EXPECT_EQ(loss.observe(report_d, t1 + std::chrono::milliseconds{200}),
              (std::vector<std::string>{
                  "{\"event\":\"decode_loss\",\"reason\":\"expiry\",\"count\":2,"
                  "\"awaiting_idr\":false}"}));
}

TEST(DummyDisplayContractRender, TelemetryBlockedSinkDoesNotBlockProducersOrPainting) {
    static_cast<void>(qt_app());
    CountingInputSink input;
    aa::display::qt_adapter::ProjectionWidget widget(input, VideoProfile{2, 2, 30});

    std::mutex block_mutex;
    std::condition_variable block_cv;
    bool allow_sink = false;
    std::atomic<bool> sink_entered{false};

    auto blocking_sink = [&](const std::string&) -> bool {
        sink_entered.store(true);
        std::unique_lock lock(block_mutex);
        block_cv.wait(lock, [&] { return allow_sink; });
        return true;
    };

    aa::display::TelemetryWriter writer(blocking_sink);
    widget.set_telemetry_writer(&writer);

    // Enqueue an event to enter the blocking sink
    EXPECT_TRUE(writer.enqueue("{\"event\":\"video_ipc_receive\"}"));
    const auto wait_deadline = std::chrono::steady_clock::now() + std::chrono::seconds{2};
    while (!sink_entered.load() && std::chrono::steady_clock::now() < wait_deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds{5});
    }
    ASSERT_TRUE(sink_entered.load());

    // While the sink is blocked, producer enqueue and widget paint MUST NOT block
    const auto before_paint = std::chrono::steady_clock::now();
    aa::consumer::DecodedFrame frame{1, 1, 100000, 2, 2, {80, 80, 80, 80, 128, 128}};
    widget.on_frame(frame);
    static_cast<void>(widget.grab());
    const auto after_paint = std::chrono::steady_clock::now();

    // Painting must complete quickly despite the worker thread being blocked in sink
    EXPECT_LT(after_paint - before_paint, std::chrono::milliseconds{100});

    // Unblock sink and clean shutdown
    {
        std::lock_guard lock(block_mutex);
        allow_sink = true;
    }
    block_cv.notify_all();
    EXPECT_TRUE(writer.close(std::chrono::seconds{2}));
}

TEST(DummyDisplayContractRender, TelemetryOrderedAndTimestampPreservingDelivery) {
    static_cast<void>(qt_app());
    CountingInputSink input;
    aa::display::qt_adapter::ProjectionWidget widget(input, VideoProfile{2, 2, 30});

    std::mutex out_mutex;
    std::vector<std::string> delivered;

    auto recording_sink = [&](const std::string& line) -> bool {
        std::lock_guard lock(out_mutex);
        delivered.push_back(line);
        return true;
    };

    aa::display::TelemetryWriter writer(recording_sink);
    widget.set_telemetry_writer(&writer);

    // Frame 1
    aa::ipc::VideoEndpoint rx1{};
    rx1.kind = aa::ipc::VideoEndpointKind::receive_completed;
    rx1.frame = 1;
    rx1.sequence = 10;
    rx1.timestamp_ns = 5000001;
    rx1.observed_ns = 6000001;
    EXPECT_TRUE(writer.enqueue(aa::ipc::video_endpoint_json(rx1)));

    aa::consumer::DecodeCompletion dec1{};
    dec1.frame = 1;
    dec1.sequence = 10;
    dec1.timestamp_ns = 5000001;
    dec1.submitted_ns = 6000005;
    dec1.completed_ns = 6000020;
    EXPECT_TRUE(writer.enqueue(aa::consumer::decode_completion_json(dec1)));

    aa::consumer::DecodedFrame frame1{1, 10, 5000001, 2, 2, {80, 80, 80, 80, 128, 128}};
    widget.on_frame(frame1);
    static_cast<void>(widget.grab());

    // Frame 2
    aa::ipc::VideoEndpoint rx2{};
    rx2.kind = aa::ipc::VideoEndpointKind::receive_completed;
    rx2.frame = 2;
    rx2.sequence = 11;
    rx2.timestamp_ns = 5033334;
    rx2.observed_ns = 6033334;
    EXPECT_TRUE(writer.enqueue(aa::ipc::video_endpoint_json(rx2)));

    aa::consumer::DecodeCompletion dec2{};
    dec2.frame = 2;
    dec2.sequence = 11;
    dec2.timestamp_ns = 5033334;
    dec2.submitted_ns = 6033340;
    dec2.completed_ns = 6033360;
    EXPECT_TRUE(writer.enqueue(aa::consumer::decode_completion_json(dec2)));

    aa::consumer::DecodedFrame frame2{2, 11, 5033334, 2, 2, {80, 80, 80, 80, 128, 128}};
    widget.on_frame(frame2);
    static_cast<void>(widget.grab());

    ASSERT_TRUE(writer.close(std::chrono::seconds{2}));

    std::lock_guard lock(out_mutex);
    ASSERT_EQ(delivered.size(), 6U);

    // Verify ordering
    EXPECT_NE(delivered[0].find("\"event\":\"video_ipc_receive\""), std::string::npos);
    EXPECT_NE(delivered[0].find("\"timestamp_ns\":5000001"), std::string::npos);

    EXPECT_NE(delivered[1].find("\"event\":\"video_decode_completed\""), std::string::npos);
    EXPECT_NE(delivered[1].find("\"timestamp_ns\":5000001"), std::string::npos);

    EXPECT_NE(delivered[2].find("\"event\":\"video_presented\""), std::string::npos);
    EXPECT_NE(delivered[2].find("\"scheduled_ns\":5000001"), std::string::npos);
    EXPECT_NE(delivered[2].find("\"frame\":1"), std::string::npos);

    EXPECT_NE(delivered[3].find("\"event\":\"video_ipc_receive\""), std::string::npos);
    EXPECT_NE(delivered[3].find("\"timestamp_ns\":5033334"), std::string::npos);

    EXPECT_NE(delivered[4].find("\"event\":\"video_decode_completed\""), std::string::npos);
    EXPECT_NE(delivered[4].find("\"timestamp_ns\":5033334"), std::string::npos);

    EXPECT_NE(delivered[5].find("\"event\":\"video_presented\""), std::string::npos);
    EXPECT_NE(delivered[5].find("\"scheduled_ns\":5033334"), std::string::npos);
    EXPECT_NE(delivered[5].find("\"frame\":2"), std::string::npos);
}

TEST(DummyDisplayContractRender, TelemetryHealthyShutdownDrainsAllEvents) {
    std::mutex out_mutex;
    std::vector<std::string> delivered;
    auto recording_sink = [&](const std::string& line) -> bool {
        std::lock_guard lock(out_mutex);
        delivered.push_back(line);
        return true;
    };

    aa::display::TelemetryWriter writer(recording_sink);
    constexpr std::size_t kCount = 100;
    for (std::size_t i = 0; i < kCount; ++i) {
        EXPECT_TRUE(writer.enqueue("{\"event\":\"test_event\",\"index\":" + std::to_string(i) + "}"));
    }

    EXPECT_TRUE(writer.close(std::chrono::seconds{2}));
    EXPECT_FALSE(writer.failed());
    EXPECT_EQ(writer.undelivered(), 0U);

    std::lock_guard lock(out_mutex);
    EXPECT_EQ(delivered.size(), kCount);
}

TEST(DummyDisplayContractRender, TelemetryQueueSaturationAndSinkFailureFailClosed) {
    // 1. Sink failure fails closed
    {
        auto failing_sink = [&](const std::string& line) -> bool {
            if (line.find("trigger_fail") != std::string::npos) {
                return false;
            }
            return true;
        };

        aa::display::TelemetryWriter writer(failing_sink);
        EXPECT_TRUE(writer.enqueue("{\"event\":\"ok1\"}"));
        EXPECT_TRUE(writer.enqueue("{\"event\":\"trigger_fail\"}"));

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{2};
        while (!writer.failed() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds{5});
        }
        EXPECT_TRUE(writer.failed());
        // Once failed, enqueue must fail-closed
        EXPECT_FALSE(writer.enqueue("{\"event\":\"subsequent\"}"));
        EXPECT_FALSE(writer.close(std::chrono::seconds{1}));
        EXPECT_GT(writer.undelivered(), 0U);
    }

    // 2. Queue saturation fails closed
    {
        std::mutex block_mutex;
        std::condition_variable block_cv;
        bool allow_sink = false;
        std::atomic<bool> in_sink{false};

        auto blocking_sink = [&](const std::string&) -> bool {
            in_sink.store(true);
            std::unique_lock lock(block_mutex);
            block_cv.wait(lock, [&] { return allow_sink; });
            return true;
        };

        // Writer with capacity 2
        aa::display::TelemetryWriter writer(blocking_sink, 2);
        // Line 1 is popped by worker and enters sink
        EXPECT_TRUE(writer.enqueue("{\"event\":\"line1\"}"));
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{2};
        while (!in_sink.load() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds{5});
        }
        ASSERT_TRUE(in_sink.load());

        // Fill remaining queue capacity (2 items in queue)
        EXPECT_TRUE(writer.enqueue("{\"event\":\"line2\"}"));
        EXPECT_TRUE(writer.enqueue("{\"event\":\"line3\"}"));

        // Next enqueue exceeds capacity -> must return false and fail closed
        EXPECT_FALSE(writer.enqueue("{\"event\":\"overflow\"}"));
        EXPECT_TRUE(writer.failed());

        // Subsequent enqueue fails
        EXPECT_FALSE(writer.enqueue("{\"event\":\"line5\"}"));

        // Release sink
        {
            std::lock_guard lock(block_mutex);
            allow_sink = true;
        }
        block_cv.notify_all();

        EXPECT_FALSE(writer.close(std::chrono::seconds{1}));
        EXPECT_GT(writer.undelivered(), 0U);
    }
}

namespace {

// Blocking sink whose state is shared with the writer's worker, so a detached
// worker can still touch it after the test body returns (no stack lifetime UB).
struct BlockingSinkState final {
    std::mutex mutex;
    std::condition_variable cv;
    bool allow{false};
    std::atomic<bool> entered{false};

    void release() {
        {
            std::lock_guard lock(mutex);
            allow = true;
        }
        cv.notify_all();
    }
    [[nodiscard]] bool wait_entered() const {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{2};
        while (!entered.load() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds{5});
        }
        return entered.load();
    }
};

aa::display::TelemetryWriter::Sink blocking_sink(const std::shared_ptr<BlockingSinkState>& state) {
    return [state](const std::string&) -> bool {
        state->entered.store(true);
        std::unique_lock lock(state->mutex);
        state->cv.wait(lock, [&] { return state->allow; });
        return true;
    };
}

}  // namespace

TEST(DummyDisplayContractRender, TelemetryBlockedShutdownBoundedWithoutMemoryError) {
    auto sink = std::make_shared<BlockingSinkState>();
    auto writer = std::make_unique<aa::display::TelemetryWriter>(blocking_sink(sink));
    EXPECT_TRUE(writer->enqueue("{\"event\":\"will_block\"}"));
    ASSERT_TRUE(sink->wait_entered());

    // Bounded shutdown: close with a short timeout, then destroy; the
    // destructor's close() must not wait again (close is idempotent).
    const auto before_close = std::chrono::steady_clock::now();
    testing::internal::CaptureStderr();
    EXPECT_FALSE(writer->close(std::chrono::milliseconds{50}));
    EXPECT_FALSE(writer->close(std::chrono::seconds{5}));
    EXPECT_TRUE(writer->timed_out());
    EXPECT_GT(writer->undelivered(), 0U);
    writer.reset();
    // The timed-out path writes nothing: stderr may share the stuck sink.
    EXPECT_TRUE(testing::internal::GetCapturedStderr().empty());
    EXPECT_LT(std::chrono::steady_clock::now() - before_close, std::chrono::milliseconds{500});

    // The detached worker wakes after the writer is gone; it owns its state
    // and the sink's, so this must be clean under ASan.
    sink->release();
}

TEST(DummyDisplayContractRender, TestControlRepliesGoThroughWriterWithoutBlocking) {
    static_cast<void>(qt_app());
    CountingInputSink input;
    aa::display::qt_adapter::ProjectionWidget widget(input, VideoProfile{2, 2, 30});
    auto sink_state = std::make_shared<BlockingSinkState>();
    std::vector<std::string> seen;
    std::mutex seen_mutex;
    auto sink = [sink_state, &seen, &seen_mutex](const std::string& line) -> bool {
        {
            std::lock_guard lock(seen_mutex);
            seen.push_back(line);
        }
        return blocking_sink(sink_state)(line);
    };
    aa::display::TelemetryWriter writer(sink);
    const int stdin_flags = ::fcntl(0, F_GETFL, 0);
    {
        // The channel announces itself on construction; with stdout stuck
        // that must still return at once (the reply is only queued).
        const auto before = std::chrono::steady_clock::now();
        aa::display::testcontrol::Channel channel(widget, nullptr, &writer);
        EXPECT_LT(std::chrono::steady_clock::now() - before, std::chrono::milliseconds{100});
        ASSERT_TRUE(sink_state->wait_entered());
    }
    if (stdin_flags >= 0) {
        static_cast<void>(::fcntl(0, F_SETFL, stdin_flags));
    }
    sink_state->release();
    EXPECT_TRUE(writer.close(std::chrono::seconds{2}));
    std::lock_guard lock(seen_mutex);
    ASSERT_EQ(seen.size(), 1U);
    EXPECT_EQ(seen[0], "{\"event\":\"ready\"}\n");
}

TEST(DummyDisplayContractRender, TelemetryDrainWaitsForInFlightWrite) {
    auto sink = std::make_shared<BlockingSinkState>();
    aa::display::TelemetryWriter writer(blocking_sink(sink));
    EXPECT_TRUE(writer.enqueue("{\"event\":\"last\"}"));
    ASSERT_TRUE(sink->wait_entered());
    // The queue is empty but the only event is still inside the sink.
    EXPECT_FALSE(writer.drain(std::chrono::milliseconds{50}));
    sink->release();
    EXPECT_TRUE(writer.drain(std::chrono::seconds{2}));
    EXPECT_TRUE(writer.close(std::chrono::seconds{2}));
}

TEST(DummyDisplayContractRender, ShutdownBlockedStderrDiagnosticsExitsBoundedAndSilent) {
    auto sink = std::make_shared<BlockingSinkState>();
    aa::display::TelemetryWriter diagnostics(blocking_sink(sink), 4);
    aa::display::TelemetryWriter telemetry([](const std::string&) { return true; });
    EXPECT_TRUE(diagnostics.enqueue("stopping: Stop failed (busy)\n"));
    ASSERT_TRUE(sink->wait_entered());
    EXPECT_TRUE(telemetry.enqueue("{\"event\":\"ok\"}"));

    std::vector<std::string> reported;
    const auto before = std::chrono::steady_clock::now();
    const int outcome = aa::display::shutdown::finish(
        0, diagnostics, telemetry, [&](const std::string& line) { reported.push_back(line); },
        std::chrono::milliseconds{50});
    EXPECT_EQ(outcome, aa::display::shutdown::kSinkTimedOut);
    EXPECT_TRUE(reported.empty());  // stderr is stuck: write nothing more
    EXPECT_LT(std::chrono::steady_clock::now() - before, std::chrono::milliseconds{500});
    sink->release();
}

TEST(DummyDisplayContractRender, ShutdownFailedStderrDiagnosticsChangesExitStatus) {
    aa::display::TelemetryWriter diagnostics([](const std::string&) { return false; }, 4);
    aa::display::TelemetryWriter telemetry([](const std::string&) { return true; });
    EXPECT_TRUE(diagnostics.enqueue("stopping: Stop failed (busy)\n"));
    EXPECT_TRUE(telemetry.enqueue("{\"event\":\"ok\"}"));

    std::vector<std::string> reported;
    const auto report = [&](const std::string& line) { reported.push_back(line); };
    EXPECT_EQ(aa::display::shutdown::finish(0, diagnostics, telemetry, report),
              aa::display::shutdown::kEventsUndelivered);
    ASSERT_EQ(reported.size(), 1U);
    EXPECT_NE(reported[0].find("diagnostic line(s) undelivered"), std::string::npos);

    // A failing event loop keeps its own status.
    aa::display::TelemetryWriter diagnostics2([](const std::string&) { return false; }, 4);
    aa::display::TelemetryWriter telemetry2([](const std::string&) { return true; });
    EXPECT_TRUE(diagnostics2.enqueue("x\n"));
    EXPECT_EQ(aa::display::shutdown::finish(2, diagnostics2, telemetry2, report), 2);
}

TEST(DummyDisplayContractRender, ShutdownHealthyWritersKeepOutcome) {
    std::vector<std::string> lines;
    aa::display::TelemetryWriter diagnostics(
        [&](const std::string& line) { lines.push_back(line); return true; }, 4);
    aa::display::TelemetryWriter telemetry([](const std::string&) { return true; });
    EXPECT_TRUE(diagnostics.enqueue("stopping: Stop failed (busy)\n"));
    std::vector<std::string> reported;
    EXPECT_EQ(aa::display::shutdown::finish(0, diagnostics, telemetry,
                                            [&](const std::string& l) { reported.push_back(l); }),
              0);
    EXPECT_TRUE(reported.empty());
    EXPECT_EQ(lines.size(), 1U);
}

TEST(DummyDisplayContractRender, TelemetrySaturatedQueueWithBlockedSinkDoesNotBlockPainting) {
    static_cast<void>(qt_app());
    CountingInputSink input;
    aa::display::qt_adapter::ProjectionWidget widget(input, VideoProfile{2, 2, 30});
    auto sink = std::make_shared<BlockingSinkState>();
    aa::display::TelemetryWriter writer(blocking_sink(sink), 2);
    widget.set_telemetry_writer(&writer);
    EXPECT_TRUE(writer.enqueue("{\"event\":\"blocks\"}"));
    ASSERT_TRUE(sink->wait_entered());

    // Stdout is stuck and the queue overflows: every presentation after that
    // is rejected, yet painting stays fast and writes nothing to any stream.
    testing::internal::CaptureStderr();
    const auto before = std::chrono::steady_clock::now();
    for (std::uint64_t frame = 1; frame <= 8; ++frame) {
        aa::consumer::DecodedFrame decoded{frame, frame, 100000 * frame, 2, 2,
                                           {80, 80, 80, 80, 128, 128}};
        widget.on_frame(decoded);
        static_cast<void>(widget.grab());
    }
    const auto elapsed = std::chrono::steady_clock::now() - before;
    EXPECT_TRUE(testing::internal::GetCapturedStderr().empty());
    EXPECT_LT(elapsed, std::chrono::milliseconds{500});
    EXPECT_TRUE(writer.failed());
    EXPECT_GT(writer.undelivered(), 0U);

    widget.set_telemetry_writer(nullptr);
    sink->release();
    EXPECT_FALSE(writer.close(std::chrono::seconds{2}));
    EXPECT_FALSE(writer.timed_out());
}

struct FrameRecord final {
    std::uint64_t frame{};
    std::uint64_t sequence{};
    std::uint64_t timestamp_ns{};
    std::uint16_t width{};
    std::uint16_t height{};
};

class RecordingFrameTarget final : public FrameTarget {
public:
    void on_frame(const aa::consumer::DecodedFrame& frame) override {
        records.push_back(
            {frame.frame, frame.sequence, frame.timestamp_ns, frame.width, frame.height});
    }
    std::vector<FrameRecord> records{};
};

class TeeFrameTarget final : public FrameTarget {
public:
    TeeFrameTarget(FrameTarget& first, FrameTarget& second) : first_(first), second_(second) {}
    void on_frame(const aa::consumer::DecodedFrame& frame) override {
        first_.on_frame(frame);
        second_.on_frame(frame);
    }

private:
    FrameTarget& first_;
    FrameTarget& second_;
};

class SequenceIds final : public aa::ipc::PairingIdSource {
public:
    [[nodiscard]] aa::core::PairingRequestId next() override {
        return aa::core::PairingRequestId{next_++};
    }

private:
    std::uint64_t next_{1000};
};

class RejectPhones final : public aa::ipc::PhoneDirectory {
public:
    [[nodiscard]] aa::core::Result<void> forget(aa::core::PhoneId) override {
        return aa::Error{ErrorCode::invalid_argument};
    }

    // Task-27 PhoneDirectory seam (fail-closed): pairing is always rejected,
    // cancellation is a no-op and nothing ever expires.
    [[nodiscard]] aa::core::Result<void> pairing_requested(aa::core::PairingRequestId) override {
        return aa::Error{ErrorCode::invalid_argument};
    }
    [[nodiscard]] aa::core::Result<aa::core::PhoneId> pairing_confirmed(
        aa::core::PairingRequestId) override {
        return aa::Error{ErrorCode::invalid_argument};
    }
    void pairing_cancelled(aa::core::PairingRequestId) override {}
    [[nodiscard]] std::vector<aa::core::PairingRequestId> reap_expired() override { return {}; }
    [[nodiscard]] std::vector<aa::core::PairingRequestId> take_invalidated_pairings() override {
        return {};
    }
};

struct ServiceHarness final {
    SequenceIds ids{};
    RejectPhones phones{};
    std::optional<aa::ipc::ControlBusService> service{};
    std::thread dispatch{};
    std::atomic<bool> running{true};

    static std::unique_ptr<ServiceHarness> start(aa::config::ContentMargins* margins = nullptr,
                                                 aa::ipc::ProjectionPolicy* policy = nullptr,
                                                 aa::ipc::ResourceModePolicy mode = {}) {
        auto harness = std::make_unique<ServiceHarness>();
        auto started = aa::ipc::ControlBusService::start(
            aa::ipc::ControlBusService::Config{aa::ipc::current_uid(), false, std::move(mode)},
            aa::ipc::ControlBusService::Deps{harness->ids, harness->phones, nullptr, {}, policy, {}, margins});
        if (!started.has_value()) {
            return nullptr;
        }
        harness->service.emplace(std::move(started.value()));
        harness->dispatch = std::thread([ptr = harness.get()] {
            while (ptr->running.load()) {
                auto step = ptr->service->cycle(Milliseconds{50});
                if (!step.has_value() && step.error().code() == ErrorCode::transport_closed) {
                    break;
                }
            }
        });
        return harness;
    }

    ~ServiceHarness() {
        running.store(false);
        if (dispatch.joinable()) {
            dispatch.join();
        }
        if (service.has_value()) {
            service->close();
        }
    }
};

TEST(DummyDisplayContractRender, MarginsCommandReportsARealBusRefusalAsInvalidArgs) {
    // #335: the receiver refuses a too-small pane with D-Bus InvalidArgs. Through
    // the real client conversion the stdin margins command must say invalid_args.
    constexpr aa::config::ScreenExtent extent{1280, 720};
    aa::config::ContentMargins margins{{}, {{extent}}};
    static_cast<void>(margins.begin(std::array{extent}));
    margins.select(extent);
    auto receiver = ServiceHarness::start(&margins);
    ASSERT_TRUE(receiver);
    auto connected = ControlBusClient::connect();
    ASSERT_TRUE(connected);
    auto& client = connected.value();
    ASSERT_TRUE(client.register_consumer(BusName{"org.custom.DummyDisplayTestMarginRefusal"}));
    using Channel = aa::display::testcontrol::Channel;
    const auto refused = client.set_content_margins({extent, {0, 0, 961, 0}});
    EXPECT_EQ(Channel::margins_reply_line(Channel::margin_reply_for(refused)),
              R"({"event":"err","cmd":"margins","reason":"invalid_args"})");
    const auto accepted = client.set_content_margins({extent, {0, 0, 640, 0}});
    EXPECT_EQ(Channel::margins_reply_line(Channel::margin_reply_for(accepted)),
              R"({"event":"ok","cmd":"margins","outcome":"pending"})");
}

TEST(DummyDisplayContractRender, DelayedMarginStatusLetsVideoPumpKeepTicking) {
    static_cast<void>(qt_app());
    constexpr aa::config::ScreenExtent extent{1280, 720};
    aa::config::ContentMargins margins{{}, {{extent}}};
    static_cast<void>(margins.begin(std::array{extent}));
    margins.select(extent);
    auto receiver = ServiceHarness::start(&margins);
    ASSERT_TRUE(receiver);
    auto connected = ControlBusClient::connect();
    ASSERT_TRUE(connected);
    auto& client = connected.value();
    ASSERT_TRUE(client.register_consumer(BusName{"org.custom.DummyDisplayTestMarginStatus"}));
    receiver->running.store(false);
    receiver->dispatch.join();

    // The receiver is still connected, with dispatch paused until after the
    // GUI loop. A blocking status exchange would prevent repeated pump ticks.
    QEventLoop loop;
    QTimer pump;
    aa::display::pump::configure(pump);
    int ticks = 0;
    QObject::connect(&pump, &QTimer::timeout, [&] {
        static_cast<void>(client.wait_signal(Milliseconds{0}));
        ++ticks;
    });
    const auto before = std::chrono::steady_clock::now();
    const auto first = client.poll_content_margins_status();
    ASSERT_TRUE(first);
    ASSERT_FALSE(first.value());
    QTimer status_timer;
    int status_ticks = 0;
    QObject::connect(&status_timer, &QTimer::timeout, [&] {
        const auto status = client.poll_content_margins_status();
        EXPECT_TRUE(status && !status.value());
        ++status_ticks;
    });
    pump.start();
    status_timer.start(20);
    QTimer::singleShot(120, &loop, &QEventLoop::quit);
    loop.exec();
    status_timer.stop();
    pump.stop();
    EXPECT_GE(ticks, 5);
    EXPECT_GE(status_ticks, 2);
    EXPECT_LT(std::chrono::steady_clock::now() - before, std::chrono::milliseconds{1000});

    // Dispatch resumes and the same registered connection receives geometry.
    for (int attempt = 0; attempt < 10; ++attempt) {
        ASSERT_TRUE(receiver->service->cycle(Milliseconds{10}));
        static_cast<void>(client.wait_signal(Milliseconds{0}));
        const auto status = client.poll_content_margins_status();
        ASSERT_TRUE(status);
        if (status.value()) {
            EXPECT_EQ(status.value()->at("width"), "1280");
            EXPECT_EQ(status.value()->at("outcome"), "idle");
            return;
        }
    }
    ADD_FAILURE() << "The delayed status reply was never delivered";
}

DecodeSessionFactory counting_factory(int* opens, DecodeSessionFactory inner) {
    return [opens, inner = std::move(inner)](const aa::consumer::DecodeConfig& config) {
        ++*opens;
        return inner(config);
    };
}

DecodeSessionFactory rejecting_factory() {
    return [](const aa::consumer::DecodeConfig&) -> aa::core::Result<std::unique_ptr<DecodeSession>> {
        return aa::Error{ErrorCode::channel_decode_unavailable};
    };
}

DisplayConfig test_config(const std::string& consumer_suffix) {
    DisplayConfig config{};
    config.consumer_name = BusName{"org.custom.DummyDisplayTest" + consumer_suffix};
    config.viewport = Viewport{1280, 720, 160};
    config.caps = kCaps;
    config.video_connect_budget = aa::core::Milliseconds{50};
    return config;
}

std::vector<AnnexBUnit> fixture_units() {
    return parse_annexb_units(read_file(fixture_path()));
}

std::string private_runtime_dir() {
    char pattern[] = "/tmp/aa-dummy-display-XXXXXX";
    const char* dir = ::mkdtemp(pattern);
    return dir == nullptr ? std::string{} : std::string{dir};
}

// Joins a worker thread at scope exit so assertion failures cannot skip the
// join and hit std::terminate.
class ThreadGuard final {
public:
    explicit ThreadGuard(std::thread& worker) : worker_(worker) {}
    ~ThreadGuard() {
        if (worker_.joinable()) {
            worker_.join();
        }
    }
    ThreadGuard(const ThreadGuard&) = delete;
    ThreadGuard& operator=(const ThreadGuard&) = delete;

private:
    std::thread& worker_;
};

} // namespace

TEST(DummyDisplayContractControl, RegisterViewportStartStopOverRealContract) {
    // Given: a running live service export and the display's contract client.
    auto service = ServiceHarness::start();
    ASSERT_NE(service, nullptr);
    auto client = ControlBusClient::connect();
    ASSERT_TRUE(client.has_value());
    const auto owner = client.value().receiver_owner();
    ASSERT_TRUE(owner.has_value());
    ASSERT_TRUE(owner.value().has_value());
    qt_app();
    RecordingFrameTarget frames{};
    auto controller = DisplayController::attach(
        DisplayController::Deps{client.value(), rejecting_factory(), frames},
        test_config("A"));
    ASSERT_TRUE(controller.has_value());
    EXPECT_EQ(controller.value().state(), DisplayState::idle);
    EXPECT_EQ(controller.value().frames_presented(), 0U);

    // When: projection is requested and stopped through the real contract.
    ASSERT_TRUE(client.value().start_projection().has_value());
    const auto projecting = client.value().get_state();
    ASSERT_TRUE(projecting.has_value());
    ASSERT_TRUE(client.value().stop_projection().has_value());
    const auto stopped = client.value().get_state();
    ASSERT_TRUE(stopped.has_value());
    bool saw_projecting_signal = false;
    bool saw_stopped_signal = false;
    for (int attempt = 0; attempt < 16; ++attempt) {
        auto signal = client.value().wait_signal(Milliseconds{250});
        if (!signal.has_value()) {
            break;
        }
        if (signal.value().member == "StateChanged" &&
            signal.value().projection == ProjectionState::projecting) {
            saw_projecting_signal = true;
        }
        if (signal.value().member == "StateChanged" &&
            signal.value().projection == ProjectionState::stopped) {
            saw_stopped_signal = true;
        }
    }

    // Then: GetState tracks the transitions and the declared events arrive as
    // REAL D-Bus signals.
    EXPECT_EQ(projecting.value().projection, ProjectionState::projecting);
    EXPECT_EQ(stopped.value().projection, ProjectionState::stopped);
    EXPECT_TRUE(saw_projecting_signal);
    EXPECT_TRUE(saw_stopped_signal);
    EXPECT_EQ(controller.value().consumer(), projecting.value().consumer);
    EXPECT_EQ(controller.value().state(), DisplayState::idle);
}

TEST(DummyDisplayContractControl, SecondConsumerRejectedAndViewportRoundTrips) {
    // Given: one registered display consumer.
    auto service = ServiceHarness::start();
    ASSERT_NE(service, nullptr);
    auto first = ControlBusClient::connect();
    ASSERT_TRUE(first.has_value());
    RecordingFrameTarget frames{};
    auto controller = DisplayController::attach(
        DisplayController::Deps{first.value(), rejecting_factory(), frames},
        test_config("B"));
    ASSERT_TRUE(controller.has_value());

    // When: a second same-UID consumer tries to register.
    auto second = ControlBusClient::connect();
    ASSERT_TRUE(second.has_value());
    const auto denied = second.value().register_consumer(BusName{"org.custom.DummyDisplayTestB2"});

    // Then: the single-consumer rule rejects it typed, and read status stays
    // open to every caller.
    ASSERT_FALSE(denied.has_value());
    EXPECT_EQ(denied.error().code(), ErrorCode::ipc_consumer_rejected);
    EXPECT_TRUE(second.value().ping().has_value());

    // And: the failed registration UNWOUND its name acquisition - a third
    // connection can acquire the rejected client's proposed name WHILE the
    // rejected client is still alive (the old code left the name owned by the
    // failed registrant, and a queued request would even inherit it later).
    auto third = aa::ipc::dbus_adapter::BusConnection::connect_session();
    ASSERT_TRUE(third.has_value());
    const auto acquired =
        third.value().request_name(BusName{"org.custom.DummyDisplayTestB2"});
    EXPECT_TRUE(acquired.has_value())
        << "rejected registrant must not keep (or queue) its proposed name";
}

void render_replay(bool with_gap, bool legacy = false) {
    // Given: a live service export, the display consumer and a replay stream
    // served over the task-22 video channel from the checked fixture.
    auto service = ServiceHarness::start();
    ASSERT_NE(service, nullptr);
    auto client = ControlBusClient::connect();
    ASSERT_TRUE(client.has_value());
    qt_app();
    CountingInputSink sink;
    aa::display::qt_adapter::ProjectionWidget widget(sink, kCaps);
    RecordingFrameTarget recorder{};
    TeeFrameTarget tee(widget, recorder);
    int helper_opens = 0;
    auto config = test_config("Render");
    std::vector<std::string> withheld;
    config.on_diagnostic = [&](std::string line) {
        if (line.find("video_withheld") != std::string::npos) { withheld.push_back(std::move(line)); }
    };
    auto controller = DisplayController::attach(
        DisplayController::Deps{client.value(), counting_factory(&helper_opens,
                                                                 helper_decode_sessions()),
                                tee},
        config);
    ASSERT_TRUE(controller.has_value());

    const auto units = fixture_units();
    ASSERT_EQ(units.size(), 90U);
    const auto expected = with_gap ? 70U : 90U;
    const auto runtime = private_runtime_dir();
    ASSERT_FALSE(runtime.empty());
    const auto socket = aa::ipc::video_socket_path_in(runtime);
    auto server = aa::ipc::VideoServer::listen(socket, aa::ipc::VideoServerOptions{{},
                                                                                   aa::ipc::current_uid()});
    ASSERT_TRUE(server.has_value());
    std::atomic<bool> feeder_ok{true};
    std::thread feeder([&] {
        if (legacy) {
            // As in 1.17, send valid server limits before rejecting DPL1.
            pollfd ready{server.value().native_handle(), POLLIN, 0};
            ASSERT_EQ(::poll(&ready, 1, 5000), 1);
            const int fd = ::accept(ready.fd, nullptr, nullptr);
            ASSERT_GE(fd, 0);
            std::array<std::uint8_t, aa::ipc::kLimitsRecordBytes> record{};
            aa::ipc::encode_limits_record(record, {});
            EXPECT_EQ(::send(fd, record.data(), record.size(), MSG_NOSIGNAL), 32);
            EXPECT_EQ(::recv(fd, record.data(), record.size(), 0), 32);
            ::close(fd);
            EXPECT_NE(record[24], 0);
        }
        auto producer = server.value().accept_consumer(Milliseconds{10000});
        if (!producer.has_value()) {
            feeder_ok.store(false);
            return;
        }
        EXPECT_EQ(producer.value().limits().presentation_deadlines, !legacy);
        for (std::size_t index = 0; index < units.size(); ++index) {
            auto sent = producer.value().send_access_unit(aa::ipc::VideoSendRequest{
                static_cast<std::uint64_t>(index),
                kTimestampBaseNs + static_cast<std::uint64_t>(index) * kFramePeriodNs,
                units[index].idr, units[index].data, {},
                with_gap && index >= 10 && index < 30 ? 200'000'000U : 0U});
            if (!sent.has_value()) {
                feeder_ok.store(false);
                return;
            }
        }
        producer.value().close();
    });
    ThreadGuard feeder_guard(feeder);

    // When: the display requests projection and pumps the stream.
    const auto started = controller.value().start_projection(socket);
    ASSERT_TRUE(started.has_value()) << "start_projection failed";
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{120};
    while (controller.value().frames_presented() < expected &&
           std::chrono::steady_clock::now() < deadline) {
        auto pumped = controller.value().pump(Milliseconds{50});
        ASSERT_TRUE(pumped.has_value());
    }
    static_cast<void>(controller.value().pump(Milliseconds{250}));

    // Then: the todo-23 helper decoded the todo-22 stream; every frame kept
    // the channel metadata and the correct dimensions.
    EXPECT_EQ(controller.value().frames_presented(), expected);
    EXPECT_TRUE(feeder_ok.load());
    ASSERT_EQ(withheld.size(), units.size() - expected);
    if (with_gap) { EXPECT_NE(withheld.back().find(R"("frames_withheld":20)"), std::string::npos); }
    EXPECT_EQ(helper_opens, 1);
    ASSERT_EQ(recorder.records.size(), expected);
    for (std::size_t index = 0; index < recorder.records.size(); ++index) {
        const auto source = index + (with_gap && index >= 10 ? 20U : 0U);
        EXPECT_EQ(recorder.records[index].width, 1280U);
        EXPECT_EQ(recorder.records[index].height, 720U);
        EXPECT_EQ(recorder.records[index].frame, static_cast<std::uint64_t>(source));
        EXPECT_EQ(recorder.records[index].timestamp_ns,
                  kTimestampBaseNs + static_cast<std::uint64_t>(source) * kFramePeriodNs);
        if (index > 0) {
            EXPECT_LT(recorder.records[index - 1].timestamp_ns,
                      recorder.records[index].timestamp_ns);
        }
    }
    const auto render = widget.grab();
    EXPECT_FALSE(render.isNull());
    EXPECT_EQ(render.width(), 1280);
    EXPECT_EQ(render.height(), 720);
    EXPECT_GE(widget.frames_painted(), 1U);
}

TEST(DummyDisplayContractRender, ReplayFixtureRendersThroughHelperAndChannel) {
    render_replay(false);
}

TEST(DummyDisplayContractRender, ExpiredPicturesDecodeWithoutReachingTheWidget) {
    render_replay(true);
}

TEST(DummyDisplayContractRender, RetriesARejectedDeadlineOfferWithLegacyLimits) {
    render_replay(false, true);
}

TEST(DummyDisplayContractRender, PathAndRefusalReportsRetryWithoutAnotherDecoderOpen) {
    struct Scenario {
        std::string_view path;
        std::string_view cause;
        ErrorCode failure;
    };
    for (const auto& scenario : {Scenario{"software", "", ErrorCode::timeout},
                                 Scenario{"", "layout_unqualified", ErrorCode::transport_io}}) {
        SCOPED_TRACE(scenario.path.empty() ? scenario.cause : scenario.path);
        VideoPathReportQueue reports;
        constexpr std::uint64_t projection = 42;
        VideoPathReportQueue::Clock::time_point now{};
        const auto clock = [&] { return now; };
        int attempts = 0;
        const auto send = [&](std::uint64_t token, std::string_view path, std::string_view cause)
            -> aa::core::Result<void> {
            EXPECT_EQ(token, projection);
            EXPECT_EQ(path, scenario.path);
            EXPECT_EQ(cause, scenario.cause);
            if (++attempts == 1) {
                now += std::chrono::seconds{1};
                return aa::Error{scenario.failure};
            }
            return {};
        };
        ASSERT_TRUE(reports.update(projection, scenario.path, scenario.cause));
        ASSERT_FALSE(reports.flush(projection, clock, send));
        EXPECT_TRUE(reports.flush(projection, clock, send));
        EXPECT_EQ(attempts, 1);
        now += VideoPathReportQueue::kRetryInterval;
        EXPECT_TRUE(reports.flush(projection, clock, send));
        EXPECT_EQ(attempts, 2);
        EXPECT_FALSE(reports.update(projection, scenario.path, scenario.cause));
        now += VideoPathReportQueue::kRetryInterval;
        EXPECT_TRUE(reports.flush(projection, clock, send));
        EXPECT_EQ(attempts, 2);
    }
}

// Review of #366 round 5: the restart exit's terminal report goes out despite
// a retry backoff the queue inherited from an earlier failed report, survives
// one transient failure, and the exit waits for it only up to the deadline.
TEST(DummyDisplayContractRender, ARestartExitDeliversItsTerminalReportWithinTheDeadline) {
    constexpr std::uint64_t projection = 42;
    using Clock = TerminalReportExit::Clock;
    Clock::time_point now{std::chrono::seconds{100}};
    const auto clock = [&] { return now; };
    std::vector<std::string> sent;
    int transient = 0; // failures still to return
    const auto send = [&](std::uint64_t, std::string_view path, std::string_view cause) -> aa::core::Result<void> {
        sent.push_back(std::string{path} + "/" + std::string{cause});
        if (transient > 0) {
            --transient;
            return aa::Error{ErrorCode::timeout};
        }
        return {};
    };
    // The single-shot timer the display arms: one deadline callback.
    std::vector<std::pair<std::chrono::milliseconds, std::function<void()>>> timers;
    const auto schedule = [&](std::chrono::milliseconds delay, std::function<void()> fn) {
        timers.emplace_back(delay, std::move(fn));
    };
    int exits = 0;

    // The nvdec_cpu success timed out once: the queue now backs off 500 ms.
    VideoPathReportQueue reports;
    ASSERT_TRUE(reports.update(projection, "nvdec_cpu", ""));
    transient = 1;
    ASSERT_FALSE(reports.flush(projection, clock, send));
    // The latch trips: the terminal report replaces it, and the next send
    // fails once more.
    ASSERT_TRUE(reports.update(projection, "", "restart_required"));
    EXPECT_TRUE(reports.flush(projection, clock, send)); // an ordinary flush sends nothing yet
    EXPECT_EQ(sent.size(), 1U);
    TerminalReportExit exit{[&] { ++exits; }};
    exit.begin(now, schedule);
    ASSERT_EQ(timers.size(), 1U);
    EXPECT_EQ(timers[0].first, TerminalReportExit::kDeadline);
    transient = 1;
    exit.step(reports, projection, now, send); // sent at once, failed
    ASSERT_EQ(sent.size(), 2U);
    EXPECT_EQ(sent.back(), "/restart_required");
    EXPECT_EQ(exits, 0);
    now += std::chrono::milliseconds{10};
    exit.step(reports, projection, now, send); // between attempts
    EXPECT_EQ(sent.size(), 2U);
    now += TerminalReportExit::kRetry;
    exit.step(reports, projection, now, send); // delivered: exit
    ASSERT_EQ(sent.size(), 3U);
    EXPECT_EQ(sent.back(), "/restart_required");
    EXPECT_EQ(exits, 1);
    timers[0].second(); // the deadline timer still fires: no second exit
    EXPECT_EQ(exits, 1);

    // A receiver that never answers: the deadline timer exits.
    VideoPathReportQueue silent;
    ASSERT_TRUE(silent.update(projection, "", "restart_required"));
    TerminalReportExit bounded{[&] { ++exits; }};
    bounded.begin(now, schedule);
    transient = 1000;
    for (int pass = 0; pass < 5; ++pass) {
        bounded.step(silent, projection, now, send);
        now += TerminalReportExit::kRetry;
    }
    EXPECT_EQ(exits, 1);
    timers.back().second();
    EXPECT_EQ(exits, 2);

    // The projection is gone: nothing to report, exit at once.
    VideoPathReportQueue gone;
    ASSERT_TRUE(gone.update(projection, "", "restart_required"));
    TerminalReportExit ended{[&] { ++exits; }};
    ended.begin(now, schedule);
    const auto before = sent.size();
    ended.step(gone, 0, now, send);
    EXPECT_EQ(sent.size(), before);
    EXPECT_EQ(exits, 3);
}

// Review of #366 round 6: the terminal report fails once, then the receiver
// goes away before the next attempt (the pump stops and the client is gone).
// Losing the receiver exits at once, and without it the deadline timer
// would: the exit never depends on the pump.
TEST(DummyDisplayContractRender, AReceiverLostDuringTheRestartExitStillExits) {
    constexpr std::uint64_t projection = 42;
    TerminalReportExit::Clock::time_point now{std::chrono::seconds{100}};
    const auto fail = [](std::uint64_t, std::string_view, std::string_view) -> aa::core::Result<void> {
        return aa::Error{ErrorCode::timeout};
    };
    for (const bool detach_seen : {true, false}) {
        SCOPED_TRACE(detach_seen ? "receiver_lost" : "deadline");
        std::function<void()> deadline;
        int exits = 0;
        VideoPathReportQueue reports;
        ASSERT_TRUE(reports.update(projection, "", "restart_required"));
        TerminalReportExit exit{[&] { ++exits; }};
        exit.begin(now, [&](std::chrono::milliseconds delay, std::function<void()> fn) {
            EXPECT_EQ(delay, TerminalReportExit::kDeadline);
            deadline = std::move(fn);
        });
        exit.step(reports, projection, now, fail);
        EXPECT_TRUE(reports.pending());
        EXPECT_EQ(exits, 0);
        // The pump stops: step() is never called again.
        if (detach_seen) {
            exit.receiver_lost();
            EXPECT_EQ(exits, 1);
        }
        ASSERT_TRUE(deadline);
        deadline();
        EXPECT_EQ(exits, 1);
        EXPECT_TRUE(exit.finished());
    }
}

// Review of #366 round 7: an apply (F4 or test-control) during the terminal
// delivery resets the queue and queues a new attempt. Once the restart exit
// sealed the queue, neither touches it, and restart_required still goes out.
TEST(DummyDisplayContractRender, AnApplyDuringTheRestartExitDoesNotDropTheTerminalReport) {
    constexpr std::uint64_t projection = 42;
    TerminalReportExit::Clock::time_point now{std::chrono::seconds{100}};
    std::vector<std::string> sent;
    bool fail = true;
    const auto send = [&](std::uint64_t, std::string_view path, std::string_view cause) -> aa::core::Result<void> {
        sent.push_back(std::string{path} + "/" + std::string{cause});
        if (fail) return aa::Error{ErrorCode::timeout};
        return {};
    };
    int exits = 0;
    VideoPathReportQueue reports;
    ASSERT_TRUE(reports.update(projection, "", "restart_required"));
    reports.seal();
    TerminalReportExit exit{[&] { ++exits; }};
    exit.begin(now, [](std::chrono::milliseconds, std::function<void()>) {});
    exit.step(reports, projection, now, send); // the first attempt fails
    for (int apply = 0; apply < 3; ++apply) {
        reports.reset(); // what apply_now() did before reopening
        EXPECT_FALSE(reports.update(projection, "nvdec_cpu", ""));
        EXPECT_TRUE(reports.pending());
    }
    fail = false;
    now += TerminalReportExit::kRetry;
    exit.step(reports, projection, now, send);
    EXPECT_EQ(exits, 1);
    EXPECT_EQ(sent, (std::vector<std::string>{"/restart_required", "/restart_required"}));
}

TEST(DummyDisplayContractRender, PathReportQueueReplacesPendingReportsAndDiscardsRetiredProjections) {
    VideoPathReportQueue reports;
    constexpr std::uint64_t projection = 42;
    VideoPathReportQueue::Clock::time_point now{};
    const auto clock = [&] { return now; };
    const auto fail = [](std::uint64_t, std::string_view, std::string_view) -> aa::core::Result<void> {
        return aa::Error{ErrorCode::timeout};
    };
    int delivered = 0;
    const auto send = [&](std::uint64_t token, std::string_view path, std::string_view cause)
        -> aa::core::Result<void> {
        EXPECT_EQ(token, projection);
        EXPECT_TRUE(path.empty());
        EXPECT_EQ(cause, "runtime_missing");
        ++delivered;
        return {};
    };

    ASSERT_TRUE(reports.update(projection, "software", ""));
    ASSERT_FALSE(reports.flush(projection, clock, fail));
    ASSERT_TRUE(reports.update(projection, "", "runtime_missing"));
    EXPECT_TRUE(reports.flush(projection, clock, send));
    EXPECT_EQ(delivered, 0);
    now += VideoPathReportQueue::kRetryInterval;
    ASSERT_TRUE(reports.flush(projection, clock, send));
    EXPECT_EQ(delivered, 1);

    ASSERT_TRUE(reports.update(projection, "software", ""));
    ASSERT_FALSE(reports.flush(projection, clock, fail));
    now += VideoPathReportQueue::kRetryInterval;
    EXPECT_TRUE(reports.flush(projection + 1, clock, send));
    EXPECT_TRUE(reports.flush(projection, clock, send));
    EXPECT_EQ(delivered, 1);

    ASSERT_TRUE(reports.update(projection + 1, "software", ""));
    ASSERT_FALSE(reports.flush(projection + 1, clock, fail));
    reports.reset();
    now += VideoPathReportQueue::kRetryInterval;
    EXPECT_TRUE(reports.flush(projection + 1, clock, send));
    EXPECT_EQ(delivered, 1);
}

// #348: a refused open runs no path, so its records carry a null path, not
// the route a previous session ran or the default decoder's name.
TEST(DummyDisplayContractRender, TelemetryPathIsNullWhenNoDecoderRuns) {
    using aa::display::TelemetryPath;
    using aa::display::VideoPath;
    const auto record = [](const TelemetryPath& path) {
        std::string line = "{\"event\":\"video_ipc_receive\",\"frame\":1}";
        path.annotate(line);
        return line;
    };
    TelemetryPath path{VideoPath::automatic};
    EXPECT_EQ(record(path), "{\"event\":\"video_ipc_receive\",\"frame\":1,\"video_path\":null}");
    path.opened(VideoPath::software);
    EXPECT_EQ(record(path), "{\"event\":\"video_ipc_receive\",\"frame\":1,\"video_path\":\"software\"}");
    path.refused();
    EXPECT_EQ(record(path), "{\"event\":\"video_ipc_receive\",\"frame\":1,\"video_path\":null}");
    // Stop and start: the next projection's first records precede its decoder.
    path.opened(VideoPath::software);
    path.reset();
    EXPECT_EQ(record(path), "{\"event\":\"video_ipc_receive\",\"frame\":1,\"video_path\":null}");
    TelemetryPath operator_path{VideoPath::nvdec_cpu};
    operator_path.refused();
    operator_path.reset();
    EXPECT_EQ(record(operator_path), "{\"event\":\"video_ipc_receive\",\"frame\":1,\"video_path\":\"nvdec_cpu\"}");
    std::string reply = "{\"reply\":\"ok\"}";
    path.annotate(reply);
    EXPECT_EQ(reply, "{\"reply\":\"ok\"}");
}

// #347: the display names the saved profile and the recommended replacement.
TEST(DummyDisplayContractRender, ProfileUnavailableNoticeOffersTheRecommendedProfile) {
    using aa::display::profile_unavailable_notice;
    std::map<std::string, std::string> settings{{"profile.status", "awaiting_phone"},
                                                {"requested.profile", "1920x1080@60:h264"},
                                                {"preferred.profile", "1280x720@30:h264"}};
    const std::vector<std::map<std::string, std::string>> options{
        {{"kind", "path"}, {"value", "software"}, {"recommended", "true"}},
        {{"kind", "profile"}, {"value", "automatic"}, {"recommended", "false"}},
        {{"kind", "profile"}, {"value", "800x480@30:h264"}, {"recommended", "true"}},
        {{"kind", "profile"}, {"value", "1920x1080@60:h264"}, {"recommended", "false"}, {"available", "false"}}};
    EXPECT_EQ(profile_unavailable_notice(settings, options), "");
    settings["profile.status"] = "profile_unavailable";
    settings["session.profile"] = "1920x1080@60:h264";
    EXPECT_EQ(profile_unavailable_notice(settings, options),
              "Video profile 1920x1080@60:h264 is unavailable. Press F12 to choose another. "
              "Recommended: 800x480@30:h264. No phone session starts until then.");
    EXPECT_EQ(profile_unavailable_notice(settings, {}),
              "Video profile 1920x1080@60:h264 is unavailable. Press F12 to choose another. "
              "Recommended: 1280x720@30:h264. No phone session starts until then.");
}

// #348 item 3: Return and keypad Enter confirm the highlighted F10/F12 choice
// from whichever child has focus. Escape cancels.
TEST(DummyDisplayContractControl, ChoiceDialogConfirmsWithReturnOrEnterFromAnyChild) {
    qt_app();
    const QStringList labels{"automatic  first", "1280x720@30:h264 (recommended)  second",
                             "800x480@30:h264  third"};
    struct Key {
        int key;
        Qt::KeyboardModifiers modifiers;
    };
    enum class Target { list, dialog, ok_button };
    for (const auto key : {Key{Qt::Key_Return, Qt::NoModifier}, Key{Qt::Key_Enter, Qt::KeypadModifier}}) {
        for (const auto target : {Target::list, Target::dialog, Target::ok_button}) {
            SCOPED_TRACE(std::to_string(key.key) + "/" + std::to_string(static_cast<int>(target)));
            const auto dialog = aa::display::make_choice_dialog(nullptr, "Picture profile", "prompt", labels, 1);
            dialog->show();
            QApplication::processEvents();
            auto* const list = dialog->findChild<QListView*>();
            ASSERT_NE(list, nullptr);
            EXPECT_EQ(dialog->textValue(), labels[1]);
            QKeyEvent down{QEvent::KeyPress, Qt::Key_Down, Qt::NoModifier};
            QCoreApplication::sendEvent(list, &down);
            EXPECT_EQ(dialog->textValue(), labels[2]);
            QObject* receiver = list;
            if (target == Target::dialog) receiver = dialog.get();
            if (target == Target::ok_button) {
                for (auto* const button : dialog->findChildren<QPushButton*>()) {
                    if (button->isDefault() || button->autoDefault()) receiver = button;
                }
            }
            QKeyEvent press{QEvent::KeyPress, key.key, key.modifiers};
            QCoreApplication::sendEvent(receiver, &press);
            QApplication::processEvents();
            EXPECT_EQ(dialog->result(), QDialog::Accepted);
            EXPECT_FALSE(dialog->isVisible());
            EXPECT_EQ(dialog->textValue(), labels[2]);
        }
    }
    const auto dialog = aa::display::make_choice_dialog(nullptr, "Video path", "prompt", labels, 0);
    dialog->show();
    QApplication::processEvents();
    auto* const list = dialog->findChild<QListView*>();
    ASSERT_NE(list, nullptr);
    QKeyEvent escape{QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier};
    QCoreApplication::sendEvent(list, &escape);
    QApplication::processEvents();
    EXPECT_EQ(dialog->result(), QDialog::Rejected);
    EXPECT_FALSE(dialog->isVisible());
}

// #347 review: the monitor polls without waiting for replies, reads the option
// list once per refused profile, and owns only the notice line.
TEST(DummyDisplayContractRender, ProfileNoticeMonitorPollsWithoutBlocking) {
    using Monitor = aa::display::ProfileNoticeMonitor;
    using Settings = Monitor::Settings;
    using Options = Monitor::Options;
    const Settings refused{{"profile.status", "profile_unavailable"},
                           {"session.profile", "1920x1080@60:h264"},
                           {"preferred.profile", "1280x720@30:h264"}};
    const Options options{{{"kind", "profile"}, {"value", "800x480@30:h264"}, {"recommended", "true"}}};
    std::optional<Settings> settings_reply;
    std::optional<Options> options_reply;
    int settings_polls = 0;
    int options_polls = 0;
    const auto poll_settings = [&]() -> aa::core::Result<std::optional<Settings>> {
        ++settings_polls;
        auto reply = std::move(settings_reply);
        settings_reply.reset();
        return reply;
    };
    const auto poll_options = [&]() -> aa::core::Result<std::optional<Options>> {
        ++options_polls;
        auto reply = std::move(options_reply);
        options_reply.reset();
        return reply;
    };
    std::string notice_line;
    int shows = 0;
    const auto show = [&](const std::string& text) {
        notice_line = text;
        ++shows;
    };
    Monitor monitor;
    Monitor::Clock::time_point now{std::chrono::seconds{10}};

    // A stalled receiver: the poll is outstanding and nothing waits for it.
    monitor.tick(true, now, poll_settings, poll_options, show);
    EXPECT_EQ(notice_line, "");
    settings_reply = refused;
    now += std::chrono::milliseconds{250};
    monitor.tick(true, now, poll_settings, poll_options, show);
    EXPECT_NE(notice_line.find("Recommended: 1280x720@30:h264"), std::string::npos);
    EXPECT_EQ(options_polls, 1);
    options_reply = options;
    now += std::chrono::milliseconds{250};
    monitor.tick(true, now, poll_settings, poll_options, show);
    const std::string notice = "Video profile 1920x1080@60:h264 is unavailable. Press F12 to choose another. "
                               "Recommended: 800x480@30:h264. No phone session starts until then.";
    EXPECT_EQ(notice_line, notice);

    // Later refreshes with the same refusal: no new list read, no repaint.
    const auto options_before = options_polls;
    const auto shows_before = shows;
    for (int tick = 0; tick < 16; ++tick) {
        settings_reply = refused;
        now += std::chrono::milliseconds{250};
        monitor.tick(true, now, poll_settings, poll_options, show);
    }
    EXPECT_EQ(notice_line, notice);
    EXPECT_EQ(options_polls, options_before);
    EXPECT_EQ(shows, shows_before);

    // A saved offered profile ends the refusal and clears the notice.
    now += Monitor::kRefresh;
    settings_reply = Settings{{"profile.status", "awaiting_phone"}};
    monitor.tick(true, now, poll_settings, poll_options, show);
    EXPECT_EQ(notice_line, "");
    // Not waiting: no polls start.
    const auto settings_before = settings_polls;
    now += Monitor::kRefresh;
    monitor.tick(false, now, poll_settings, poll_options, show);
    EXPECT_EQ(settings_polls, settings_before);
}

// #346: offer_unchecked replaces "Restart projection to apply." and clears
// when the key disappears, without overwriting later feedback.
TEST(DummyDisplayContractRender, MarginsReasonLineShowsAndClearsTheFallbackReason) {
    aa::display::MarginsReasonLine line;
    const std::map<std::string, std::string> unchecked{{"outcome", "next_session"}, {"reason", "offer_unchecked"}};
    const std::map<std::string, std::string> clean{{"outcome", "next_session"}};
    EXPECT_EQ(line.observe(clean, "Margins saved. Restart projection to apply."), std::nullopt);
    EXPECT_EQ(line.observe(unchecked, "Margins saved. Restart projection to apply."),
              "Margins not applied (offer_unchecked)");
    // Repeated polls leave other feedback in place.
    EXPECT_EQ(line.observe(unchecked, "Saved for the next session"), std::nullopt);
    EXPECT_EQ(line.observe(clean, "Saved for the next session"), std::nullopt);
    EXPECT_EQ(line.observe(unchecked, ""), "Margins not applied (offer_unchecked)");
    EXPECT_EQ(line.observe(clean, "Margins not applied (offer_unchecked)"), "");
    EXPECT_EQ(line.observe(clean, ""), std::nullopt);
    // #373 review: after an accepted request (reset), the same reason is shown again.
    EXPECT_EQ(line.observe(unchecked, ""), "Margins not applied (offer_unchecked)");
    line.reset();
    EXPECT_EQ(line.observe(unchecked, "Waiting for phone to confirm margins"), "Margins not applied (offer_unchecked)");
}

// #353: a reply to a query sent before a stop, a profile save or a decoder
// start never brings the notice back, even when a new wait has begun.
TEST(DummyDisplayContractRender, ProfileNoticeMonitorDropsRepliesFromAnEndedWait) {
    using Monitor = aa::display::ProfileNoticeMonitor;
    using Settings = Monitor::Settings;
    using Options = Monitor::Options;
    const Settings refused{{"profile.status", "profile_unavailable"}, {"session.profile", "1920x1080@60:h264"}};
    const Settings idle{{"profile.status", "idle"}};
    std::optional<Settings> settings_reply;
    std::optional<Options> options_reply;
    int settings_polls = 0;
    const auto poll_settings = [&]() -> aa::core::Result<std::optional<Settings>> {
        ++settings_polls;
        return std::exchange(settings_reply, std::nullopt);
    };
    const auto poll_options = [&]() -> aa::core::Result<std::optional<Options>> {
        return std::exchange(options_reply, std::nullopt);
    };
    std::string notice_line;
    const auto show = [&](const std::string& text) { notice_line = text; };
    Monitor::Clock::time_point now{std::chrono::seconds{10}};
    const auto step = [&](Monitor& monitor, bool waiting) {
        now += std::chrono::milliseconds{250};
        monitor.tick(waiting, now, poll_settings, poll_options, show);
    };

    for (const bool tick_between : {false, true}) {
        SCOPED_TRACE(tick_between ? "a not-waiting tick ran" : "restart before the next tick");
        Monitor monitor;
        step(monitor, true);
        settings_reply = refused;
        options_reply = Options{};
        step(monitor, true);
        ASSERT_NE(notice_line, "");
        // The next refresh is queued and still outstanding when projection stops.
        now += Monitor::kRefresh;
        step(monitor, true);
        const auto polls = settings_polls;
        monitor.interrupt(show);
        EXPECT_EQ(notice_line, "");
        if (tick_between) step(monitor, false);
        // Projection restarts with an offered profile; the old reply lands.
        settings_reply = refused;
        step(monitor, true);
        EXPECT_EQ(notice_line, "") << "stale reply shown";
        EXPECT_GT(settings_polls, polls);
        // A fresh query starts at once and reports the new projection.
        settings_reply = idle;
        step(monitor, true);
        EXPECT_EQ(notice_line, "");
        // A later refusal in the new wait still shows.
        now += Monitor::kRefresh;
        settings_reply = refused;
        step(monitor, true);
        step(monitor, true);
        EXPECT_NE(notice_line, "");
    }

    // #373 review: a detach drops the old connection's queries outright, so
    // the new connection's first reply is used, not discarded as stale.
    Monitor monitor;
    step(monitor, true);
    EXPECT_TRUE(settings_reply == std::nullopt);
    monitor.reset(show);
    settings_reply = refused;
    step(monitor, true);
    EXPECT_NE(notice_line, "");
    monitor.reset(show);
    EXPECT_EQ(notice_line, "");
}

// #350 review: the blocker has its own wrapped line. A failed F12 save shows
// in the error bar and cannot hide the cause or the F12 hint, down to the
// widget's 200x120 minimum.
TEST(DummyDisplayContractRender, ProfileNoticeStaysReadableBesideSaveFeedbackAtSmallSizes) {
    static_cast<void>(qt_app());
    CountingInputSink input;
    aa::display::qt_adapter::ProjectionWidget widget(input, VideoProfile{800, 480, 30});
    const std::map<std::string, std::string> settings{{"profile.status", "profile_unavailable"},
                                                      {"session.profile", "1920x1080@60:h264"},
                                                      {"preferred.profile", "1280x720@30:h264"}};
    const auto notice = aa::display::profile_unavailable_notice(settings, {});
    widget.set_notice(notice);
    widget.set_error("Could not save video settings");
    for (const auto size : {QSize{800, 480}, QSize{400, 240}, widget.minimumSize()}) {
        SCOPED_TRACE(std::to_string(size.width()) + "x" + std::to_string(size.height()));
        widget.resize(size);
        EXPECT_EQ(widget.size(), size);
        static_cast<void>(widget.grab());
        EXPECT_EQ(widget.error_text(), "Could not save video settings");
        EXPECT_EQ(widget.notice_text().toStdString(), notice);
        const auto lines = widget.notice_lines();
        ASSERT_FALSE(lines.isEmpty());
        const auto shown = lines.join(' ').toStdString();
        EXPECT_NE(shown.find("1920x1080@60:h264 is unavailable."), std::string::npos) << shown;
        EXPECT_NE(shown.find("Press F12"), std::string::npos) << shown;
        // #353: the waiting screen keeps its projection status in view.
        const auto status = widget.placeholder_status_rect();
        EXPECT_FALSE(status.isEmpty());
        EXPECT_GE(status.top(), 0);
        EXPECT_LE(status.bottom(), widget.notice_rect().top() - 1);
        EXPECT_FALSE(status.intersects(widget.notice_rect()));
    }
    EXPECT_EQ(widget.minimumSize(), (QSize{200, 120}));
    widget.set_notice({});
    EXPECT_TRUE(widget.notice_lines().isEmpty());
}

// #373 review: a cropped pane can sit under the notice. With a 240 px top
// margin at the 200x120 minimum, the status still stays clear of the notice.
TEST(DummyDisplayContractRender, ProfileNoticeLeavesTheStatusVisibleOverACroppedPane) {
    static_cast<void>(qt_app());
    CountingInputSink input;
    aa::display::qt_adapter::ProjectionWidget widget(input, VideoProfile{800, 480, 30});
    const auto geometry = aa::display::effective_margins({{"width", "800"}, {"height", "480"}, {"top", "240"},
                                                          {"bottom", "0"}, {"left", "0"}, {"right", "0"}});
    ASSERT_TRUE(geometry);
    widget.set_content_margins(*geometry);
    const std::map<std::string, std::string> settings{{"profile.status", "profile_unavailable"},
                                                      {"session.profile", "1920x1080@60:h264"},
                                                      {"preferred.profile", "1280x720@30:h264"}};
    widget.set_notice(aa::display::profile_unavailable_notice(settings, {}));
    widget.set_error("Could not save video settings");
    widget.resize(widget.minimumSize());
    ASSERT_EQ(widget.size(), (QSize{200, 120}));
    static_cast<void>(widget.grab());
    const auto status = widget.placeholder_status_rect();
    const auto notice = widget.notice_rect();
    ASSERT_FALSE(notice.isEmpty());
    EXPECT_FALSE(status.isEmpty());
    EXPECT_GE(status.top(), 0);
    EXPECT_FALSE(status.intersects(notice)) << status.y() << "-" << status.bottom() << " vs " << notice.y();
    EXPECT_NE(widget.notice_lines().join(' ').toStdString().find("Press F12"), std::string::npos);
}

TEST(DummyDisplayContractRender, VideoSettingsPollsDoNotWaitForAStalledReceiver) {
    static_cast<void>(qt_app());
    aa::ipc::VideoSettings settings({}, aa::config::default_video_profiles(), false);
    aa::ipc::ProjectionPolicy policy{.ready = true, .video = &settings};
    auto receiver = ServiceHarness::start(nullptr, &policy);
    ASSERT_TRUE(receiver);
    auto connected = ControlBusClient::connect();
    ASSERT_TRUE(connected);
    auto& client = connected.value();
    ASSERT_TRUE(client.register_consumer(BusName{"org.custom.DummyDisplayTestVideoPoll"}));
    receiver->running.store(false);
    receiver->dispatch.join();

    const auto before = std::chrono::steady_clock::now();
    for (int attempt = 0; attempt < 5; ++attempt) {
        const auto settings_poll = client.poll_video_settings();
        ASSERT_TRUE(settings_poll);
        EXPECT_FALSE(settings_poll.value());
        const auto options_poll = client.poll_video_options();
        ASSERT_TRUE(options_poll);
        EXPECT_FALSE(options_poll.value());
    }
    EXPECT_LT(std::chrono::steady_clock::now() - before, std::chrono::milliseconds{500});

    bool got_settings = false;
    bool got_options = false;
    for (int attempt = 0; attempt < 20 && !(got_settings && got_options); ++attempt) {
        ASSERT_TRUE(receiver->service->cycle(Milliseconds{10}));
        static_cast<void>(client.wait_signal(Milliseconds{0}));
        if (!got_settings) {
            const auto polled = client.poll_video_settings();
            ASSERT_TRUE(polled);
            if (polled.value()) {
                got_settings = true;
                EXPECT_EQ(polled.value()->at("requested.profile"), "automatic");
            }
        }
        if (!got_options) {
            const auto polled = client.poll_video_options();
            ASSERT_TRUE(polled);
            if (polled.value()) {
                got_options = true;
                EXPECT_FALSE(polled.value()->empty());
            }
        }
    }
    EXPECT_TRUE(got_settings);
    EXPECT_TRUE(got_options);
}

// docs/resource-handoff.md §3.2: the screen attaches beside the registered consumer.
TEST(DummyDisplayContractControl, ScreenOnlyLeavesTheControlContractToTheConsumer) {
    auto service = ServiceHarness::start(nullptr, nullptr, {aa::ipc::ResourceMode::managed, "org.custom.Grantor"});
    ASSERT_NE(service, nullptr);
    auto grantor = ControlBusClient::connect();
    ASSERT_TRUE(grantor);
    const auto registered = grantor.value().register_consumer(BusName{"org.custom.Grantor"});
    ASSERT_TRUE(registered);
    const auto runtime = private_runtime_dir();
    ASSERT_FALSE(runtime.empty());
    const auto socket = aa::ipc::video_socket_path_in(runtime);
    auto server = aa::ipc::VideoServer::listen(socket, {{}, aa::ipc::current_uid()});
    ASSERT_TRUE(server);

    auto client = ControlBusClient::connect();
    ASSERT_TRUE(client);
    RecordingFrameTarget frames{};
    auto config = test_config("ScreenOnly");
    config.screen_only = true;
    auto controller = DisplayController::attach(
        DisplayController::Deps{client.value(), rejecting_factory(), frames}, config);
    ASSERT_TRUE(controller);
    EXPECT_EQ(controller.value().state(), DisplayState::idle);
    controller.value().defer_decode_until_video();

    std::optional<aa::ipc::VideoProducer> producer;
    const auto start = [&] {
        std::thread accept([&] {
            if (auto accepted = server.value().accept_consumer(Milliseconds{2000})) {
                producer.emplace(std::move(accepted.value()));
            }
        });
        ThreadGuard guard(accept);
        return controller.value().start_projection(socket);
    };
    ASSERT_TRUE(start());
    EXPECT_EQ(controller.value().state(), DisplayState::projecting);
    // No StartProjection, and the grantor stays the consumer throughout.
    EXPECT_EQ(grantor.value().get_state().value().projection, aa::ipc::ProjectionState::stopped);
    ASSERT_TRUE(controller.value().stop_projection());
    EXPECT_EQ(controller.value().state(), DisplayState::idle);
    producer.reset();
    ASSERT_TRUE(start());
    ASSERT_TRUE(producer);

    // The receiver ends the session: the media goes and the owner attaches again.
    producer.reset();
    const auto pumped = controller.value().pump(Milliseconds{1000});
    ASSERT_FALSE(pumped);
    EXPECT_EQ(pumped.error().code(), ErrorCode::transport_closed);
    EXPECT_EQ(controller.value().state(), DisplayState::unavailable);
    controller.value().shutdown();
    EXPECT_EQ(grantor.value().get_state().value().consumer, registered.value());
}

TEST(DummyDisplayContractControl, ScreenOnlyRefusesAStandaloneReceiver) {
    auto service = ServiceHarness::start();
    ASSERT_NE(service, nullptr);
    auto client = ControlBusClient::connect();
    ASSERT_TRUE(client);
    RecordingFrameTarget frames{};
    auto config = test_config("ScreenOnlyStandalone");
    config.screen_only = true;
    const auto controller = DisplayController::attach(
        DisplayController::Deps{client.value(), rejecting_factory(), frames}, config);
    ASSERT_FALSE(controller);
    EXPECT_EQ(controller.error().code(), ErrorCode::session_illegal_transition);
    EXPECT_EQ(client.value().get_state().value().consumer, aa::core::ConsumerId{});
}

TEST(DummyDisplayContractRender, ManagedDecodeStartsWithTheWireProfile) {
    auto service = ServiceHarness::start();
    ASSERT_NE(service, nullptr);
    auto client = ControlBusClient::connect();
    ASSERT_TRUE(client);
    RecordingFrameTarget frames{};
    std::vector<aa::protocol::VideoProfile> opened;
    auto controller = DisplayController::attach(
        DisplayController::Deps{client.value(), [&](const aa::consumer::DecodeConfig& config) {
                                     opened.push_back(config.caps);
                                     return rejecting_factory()(config);
                                 }, frames},
        test_config("ManagedVideo"));
    ASSERT_TRUE(controller);
    controller.value().defer_decode_until_video();
    const auto runtime = private_runtime_dir();
    ASSERT_FALSE(runtime.empty());
    const auto socket = aa::ipc::video_socket_path_in(runtime);
    auto server = aa::ipc::VideoServer::listen(socket, {{}, aa::ipc::current_uid()});
    ASSERT_TRUE(server);
    const aa::protocol::VideoProfile wire_profile{800, 480, 30};
    const auto units = fixture_units();
    ASSERT_FALSE(units.empty());
    std::atomic<bool> sent{false};
    std::thread feeder([&] {
        auto producer = server.value().accept_consumer(Milliseconds{1000});
        if (!producer) return;
        sent.store(producer.value().send_access_unit(aa::ipc::VideoSendRequest{
            0, kTimestampBaseNs, true, units.front().data, wire_profile}).has_value());
    });
    ThreadGuard guard(feeder);
    ASSERT_TRUE(controller.value().start_projection(socket));
    EXPECT_TRUE(opened.empty());
    EXPECT_FALSE(controller.value().helper_started());
    const auto pumped = controller.value().pump(Milliseconds{1000});
    EXPECT_FALSE(pumped);
    EXPECT_TRUE(sent.load());
    EXPECT_EQ(opened, std::vector<aa::protocol::VideoProfile>{wire_profile});
    EXPECT_TRUE(controller.value().stop_projection());
}

TEST(DummyDisplayContractInput, KeyboardAndMouseNormalizeToSeamEvents) {
    // Given: a registered display consumer with its Qt surface active.
    auto service = ServiceHarness::start();
    ASSERT_NE(service, nullptr);
    auto client = ControlBusClient::connect();
    ASSERT_TRUE(client.has_value());
    qt_app();
    CountingInputSink sink;
    aa::display::qt_adapter::ProjectionWidget widget(sink, kCaps);
    widget.set_status(DisplayState::projecting);
    RecordingFrameTarget frames{};
    auto controller = DisplayController::attach(
        DisplayController::Deps{client.value(), rejecting_factory(), frames},
        test_config("Input"));
    ASSERT_TRUE(controller.has_value());

    // When: keyboard/D-pad and mouse input arrive at the Qt surface.
    QKeyEvent up_press(QEvent::KeyPress, Qt::Key_Up, Qt::NoModifier);
    QKeyEvent up_release(QEvent::KeyRelease, Qt::Key_Up, Qt::NoModifier);
    QKeyEvent key_a(QEvent::KeyPress, Qt::Key_A, Qt::NoModifier);
    QMouseEvent down_press(QEvent::MouseButtonPress, QPointF(10.5, 20.5), QPointF(10.5, 20.5),
                           Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
    QMouseEvent drag(QEvent::MouseMove, QPointF(40.0, 50.0), QPointF(40.0, 50.0), Qt::LeftButton,
                     Qt::LeftButton, Qt::NoModifier);
    QMouseEvent up(QEvent::MouseButtonRelease, QPointF(40.0, 50.0), QPointF(40.0, 50.0),
                   Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(&widget, &up_press);
    QApplication::sendEvent(&widget, &up_release);
    QApplication::sendEvent(&widget, &key_a);
    QApplication::sendEvent(&widget, &down_press);
    QApplication::sendEvent(&widget, &drag);
    QApplication::sendEvent(&widget, &up);

    // Then: the events traverse the todo-26 input seam normalized (Android
    // keycodes for keyboard/D-pad; absolute viewport pixels for mouse-to-touch).
    ASSERT_EQ(sink.events.size(), 6U);
    const auto* first_key = std::get_if<KeyEvent>(&sink.events[0]);
    ASSERT_NE(first_key, nullptr);
    EXPECT_EQ(*first_key, (KeyEvent{19, true}));
    const auto* second_key = std::get_if<KeyEvent>(&sink.events[1]);
    ASSERT_NE(second_key, nullptr);
    EXPECT_EQ(*second_key, (KeyEvent{19, false}));
    const auto* letter = std::get_if<KeyEvent>(&sink.events[2]);
    ASSERT_NE(letter, nullptr);
    EXPECT_EQ(*letter, (KeyEvent{29, true}));
    const auto* touch_down = std::get_if<TouchEvent>(&sink.events[3]);
    ASSERT_NE(touch_down, nullptr);
    EXPECT_EQ(*touch_down, (TouchEvent{10, 20, TouchAction::down}));
    const auto* touch_move = std::get_if<TouchEvent>(&sink.events[4]);
    ASSERT_NE(touch_move, nullptr);
    EXPECT_EQ(*touch_move, (TouchEvent{40, 50, TouchAction::move}));
    const auto* touch_up = std::get_if<TouchEvent>(&sink.events[5]);
    ASSERT_NE(touch_up, nullptr);
    EXPECT_EQ(*touch_up, (TouchEvent{40, 50, TouchAction::up}));
    EXPECT_EQ(widget.status_text(), QStringLiteral("projecting"));
}

TEST(DummyDisplayContractInput, LetterboxedTouchMapsIntoVideoPixels) {
    // Given: a 1280x720 surface resized to 4:3, so the video is letterboxed
    // into a centered 640x360 area with 60 px bars above and below.
    qt_app();
    CountingInputSink sink;
    aa::display::qt_adapter::ProjectionWidget widget(sink, kCaps);
    widget.resize(640, 480);
    ASSERT_EQ(widget.video_rect(), QRect(0, 60, 640, 360));
    const auto send = [&widget](QEvent::Type type, QPointF at) {
        QMouseEvent event(type, at, at, Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(&widget, &event);
    };

    // When: a gesture starts in the letterbox bar, then one starts inside the
    // video and drags past its edge.
    send(QEvent::MouseButtonPress, QPointF(10.0, 20.0));
    send(QEvent::MouseMove, QPointF(30.0, 30.0));
    send(QEvent::MouseButtonRelease, QPointF(30.0, 30.0));
    send(QEvent::MouseButtonPress, QPointF(320.0, 240.0));
    send(QEvent::MouseMove, QPointF(700.0, 470.0));
    send(QEvent::MouseButtonRelease, QPointF(700.0, 470.0));

    // Then: the bar gesture is dropped entirely; the video gesture is scaled
    // into absolute video pixels and clamped to the frame.
    ASSERT_EQ(sink.events.size(), 3U);
    EXPECT_EQ(std::get<TouchEvent>(sink.events[0]), (TouchEvent{640, 360, TouchAction::down}));
    EXPECT_EQ(std::get<TouchEvent>(sink.events[1]), (TouchEvent{1279, 719, TouchAction::move}));
    EXPECT_EQ(std::get<TouchEvent>(sink.events[2]), (TouchEvent{1279, 719, TouchAction::up}));
}

TEST(DummyDisplayContractInput, LiveUiShortcutsConsumeBothKeyEventsInEitherReleaseOrder) {
    qt_app();
    CountingInputSink sink;
    aa::display::qt_adapter::ProjectionWidget widget(sink, kCaps);
    widget.set_status(DisplayState::projecting);
    using Command = aa::ipc::TestVideoUiCommand;
    std::vector<Command> commands;
    widget.enable_test_ui_config([&](Command command) {
        commands.push_back(command);
        return true;
    });
    const auto deliver = [&](QEvent::Type type, Qt::Key key, Qt::KeyboardModifiers modifiers,
                             bool repeat = false) {
        QKeyEvent event(type, key, modifiers, {}, repeat);
        QApplication::sendEvent(&widget, &event);
    };

    for (const bool release_alt_first : {false, true}) {
        commands.clear();
        for (const auto key : {Qt::Key_1, Qt::Key_2, Qt::Key_3, Qt::Key_D, Qt::Key_N, Qt::Key_0}) {
            SCOPED_TRACE(key);
            deliver(QEvent::KeyPress, Qt::Key_Alt, Qt::AltModifier);
            deliver(QEvent::KeyPress, key, Qt::AltModifier);
            if (release_alt_first) {
                deliver(QEvent::KeyRelease, Qt::Key_Alt, Qt::NoModifier);
            }
            const auto modifiers = release_alt_first ? Qt::NoModifier : Qt::AltModifier;
            deliver(QEvent::KeyRelease, key, modifiers, true);
            deliver(QEvent::KeyPress, key, modifiers, true);
            deliver(QEvent::KeyRelease, key, modifiers);
            if (!release_alt_first) {
                deliver(QEvent::KeyRelease, Qt::Key_Alt, Qt::NoModifier);
            }
            EXPECT_TRUE(sink.events.empty());
        }
        // Alt+D / Alt+N never send the retired theme commands (#343); they
        // are still consumed so the phone never sees them as letters.
        EXPECT_EQ(commands, (std::vector{Command::full, Command::half, Command::third}));
        EXPECT_EQ(widget.video_rect(), QRect(0, 0, 1280, 720));
    }

    deliver(QEvent::KeyPress, Qt::Key_D, Qt::NoModifier);
    deliver(QEvent::KeyRelease, Qt::Key_D, Qt::NoModifier);
    EXPECT_EQ(sink.events, (std::vector<aa::ipc::InputEvent>{KeyEvent{32, true}, KeyEvent{32, false}}));
}

TEST(DummyDisplayContractInput, DayNightShortcutsUseSetDayNightAndNeverAThemeCommand) {
    // #221: Alt+D / Alt+N go to the receiver's SetDayNight hook (night-mode
    // sensor), with or without the test-only live UI hook, once per press.
    qt_app();
    for (const bool test_ui : {false, true}) {
        CountingInputSink sink;
        aa::display::qt_adapter::ProjectionWidget widget(sink, kCaps);
        widget.set_status(DisplayState::projecting);
        std::vector<aa::ipc::TestVideoUiCommand> commands;
        if (test_ui) {
            widget.enable_test_ui_config([&](aa::ipc::TestVideoUiCommand command) {
                commands.push_back(command);
                return true;
            });
        }
        std::vector<bool> requested;
        widget.set_day_night_shortcuts([&](bool night) {
            requested.push_back(night);
            return true;
        });
        for (const auto key : {Qt::Key_N, Qt::Key_D, Qt::Key_N}) {
            QKeyEvent press(QEvent::KeyPress, key, Qt::AltModifier);
            QApplication::sendEvent(&widget, &press);
            QKeyEvent repeat(QEvent::KeyPress, key, Qt::AltModifier, {}, true);
            QApplication::sendEvent(&widget, &repeat);
            QKeyEvent release(QEvent::KeyRelease, key, Qt::AltModifier);
            QApplication::sendEvent(&widget, &release);
        }
        EXPECT_EQ(requested, (std::vector<bool>{true, false, true}));
        EXPECT_TRUE(commands.empty());
        EXPECT_TRUE(sink.events.empty());
        EXPECT_EQ(widget.request_day_night(false), std::optional<bool>{true});
    }
    CountingInputSink sink;
    aa::display::qt_adapter::ProjectionWidget widget(sink, kCaps);
    EXPECT_EQ(widget.request_day_night(true), std::nullopt);
    EXPECT_EQ(aa::display::testcontrol::Channel::day_night_reply_line(std::nullopt),
              "{\"event\":\"err\",\"cmd\":\"daynight\"}");
    EXPECT_EQ(aa::display::testcontrol::Channel::day_night_reply_line(true),
              "{\"event\":\"ok\",\"cmd\":\"daynight\"}");
    EXPECT_EQ(aa::display::testcontrol::Channel::day_night_reply_line(false),
              "{\"event\":\"err\",\"cmd\":\"daynight\",\"reason\":\"failed\"}");
}

TEST(DummyDisplayContractInput, DayNightShortcutsWithoutAnyHookShowTheNoticeAndSendNoPhoneKey) {
    // Review P2-4: on a 1.0-1.8 receiver (no display.day_night, no other
    // shortcut hook) Alt+D / Alt+N stay the display's own and never reach the
    // phone as KEYCODE_D / KEYCODE_N; plain D / N still do.
    qt_app();
    CountingInputSink sink;
    aa::display::qt_adapter::ProjectionWidget widget(sink, kCaps);
    widget.set_status(DisplayState::projecting);
    for (const auto key : {Qt::Key_D, Qt::Key_N}) {
        QKeyEvent press(QEvent::KeyPress, key, Qt::AltModifier);
        QApplication::sendEvent(&widget, &press);
        QKeyEvent repeat(QEvent::KeyPress, key, Qt::AltModifier, {}, true);
        QApplication::sendEvent(&widget, &repeat);
        QKeyEvent release(QEvent::KeyRelease, key, Qt::AltModifier);
        QApplication::sendEvent(&widget, &release);
        EXPECT_TRUE(sink.events.empty()) << key;
        EXPECT_EQ(widget.error_text(), "Day/night needs a receiver with display.day_night");
    }
    QKeyEvent plain(QEvent::KeyPress, Qt::Key_D, Qt::NoModifier);
    QApplication::sendEvent(&widget, &plain);
    QKeyEvent plain_release(QEvent::KeyRelease, Qt::Key_D, Qt::NoModifier);
    QApplication::sendEvent(&widget, &plain_release);
    EXPECT_EQ(sink.events.size(), 2U);
}

TEST(DummyDisplayContractInput, CroppedPaneMapsTouchRelativeToPaneAndRestoresFullWidth) {
    qt_app();
    CountingInputSink sink;
    aa::display::qt_adapter::ProjectionWidget widget(sink, kCaps);
    widget.resize(1280, 720);
    widget.set_status(DisplayState::projecting);
    ASSERT_TRUE(widget.test_pane_ready());
    widget.set_test_pane_divisor(3);
    ASSERT_EQ(widget.video_rect(), QRect(854, 0, 426, 720));
    const auto mouse = [&widget](QEvent::Type type, QPointF at) {
        QMouseEvent event(type, at, at, Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(&widget, &event);
    };
    mouse(QEvent::MouseButtonPress, QPointF{853, 20});
    EXPECT_TRUE(sink.events.empty());
    mouse(QEvent::MouseButtonPress, QPointF{854, 30});
    mouse(QEvent::MouseMove, QPointF{1280, 720});
    widget.set_test_pane_divisor(1);
    ASSERT_EQ(sink.events.size(), 3U);
    EXPECT_EQ(std::get<TouchEvent>(sink.events[0]), (TouchEvent{0, 30, TouchAction::down}));
    EXPECT_EQ(std::get<TouchEvent>(sink.events[1]), (TouchEvent{425, 719, TouchAction::move}));
    EXPECT_EQ(std::get<TouchEvent>(sink.events[2]), (TouchEvent{425, 719, TouchAction::up}));
    EXPECT_EQ(widget.video_rect(), QRect(0, 0, 1280, 720));
}

TEST(DummyDisplayContractInput, ConfirmedMarginsMapAllEdgesRelativeToPaneInInputViewport) {
    qt_app();
    CountingInputSink sink;
    aa::display::qt_adapter::ProjectionWidget widget(sink, kCaps);
    widget.resize(1280, 720);
    widget.set_status(DisplayState::projecting);
    widget.set_input_viewport(640, 360);

    using Geometry = aa::config::ContentMargins::Geometry;
    std::optional<Geometry> requested;
    widget.set_margin_shortcuts([&](Geometry value) {
        requested = value;
        return aa::display::qt_adapter::ProjectionWidget::MarginReply{};
    });
    QKeyEvent press(QEvent::KeyPress, Qt::Key_3, Qt::AltModifier);
    QApplication::sendEvent(&widget, &press);
    ASSERT_TRUE(requested);
    EXPECT_EQ(requested->margins.left, 854U);
    EXPECT_EQ(widget.video_rect(), QRect(0, 0, 1280, 720));

    widget.set_content_margins(Geometry{{1280, 720}, {20, 40, 854, 60}});
    ASSERT_EQ(widget.video_rect(), QRect(854, 20, 366, 660));
    const auto mouse = [&widget](QEvent::Type type, QPointF at) {
        QMouseEvent event(type, at, at, Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(&widget, &event);
    };
    mouse(QEvent::MouseButtonPress, QPointF{854, 19});
    mouse(QEvent::MouseButtonPress, QPointF{1220, 20});
    EXPECT_TRUE(sink.events.empty());
    mouse(QEvent::MouseButtonPress, QPointF{854, 20});
    mouse(QEvent::MouseButtonRelease, QPointF{1280, 720});
    EXPECT_EQ(sink.events, (std::vector<aa::ipc::InputEvent>{
        TouchEvent{0, 0, TouchAction::down}, TouchEvent{182, 329, TouchAction::up}}));
}

// #493: the raster path's conversion works in blocks. Every pixel must equal
// the formula, also in the last partial block, with padded lines and for every
// chroma pair; nothing outside the picture is written.
TEST(DummyDisplayRaster, I420ConversionMatchesTheFormula) {
    const auto clamp = [](int value) { return static_cast<std::uint32_t>(std::clamp(value, 0, 255)); };
    for (const auto& [width, height] : {std::pair<std::size_t, std::size_t>{512, 512}, {54, 6}, {8, 6}, {2, 2}}) {
        const std::size_t half = width / 2;
        std::vector<std::uint8_t> y(width * height);
        std::vector<std::uint8_t> u(half * height / 2);
        std::vector<std::uint8_t> v(u.size());
        for (std::size_t i = 0; i < y.size(); ++i) { y[i] = static_cast<std::uint8_t>(i * 31 + i / width * 7); }
        for (std::size_t i = 0; i < u.size(); ++i) {
            u[i] = static_cast<std::uint8_t>(i % half); // 512 wide: all 65536 pairs
            v[i] = static_cast<std::uint8_t>(i / half);
        }
        const std::size_t pitch = width + 3;
        std::vector<std::uint32_t> pixels(pitch * height, 7U);
        aa::display::i420_to_rgb32(y.data(), u.data(), v.data(), width, height, pixels.data(), pitch);
        std::size_t wrong = 0;
        for (std::size_t row = 0; row < height; ++row) {
            for (std::size_t x = 0; x < pitch; ++x) {
                std::uint32_t expected = 7U;
                if (x < width) {
                    const int luma = y[row * width + x];
                    const int cb = u[row / 2 * half + x / 2] - 128;
                    const int cr = v[row / 2 * half + x / 2] - 128;
                    expected = 0xff000000U | clamp(luma + ((359 * cr) >> 8)) << 16U |
                               clamp(luma - ((88 * cb + 183 * cr) >> 8)) << 8U | clamp(luma + ((454 * cb) >> 8));
                }
                wrong += pixels[row * pitch + x] != expected ? 1U : 0U;
            }
        }
        EXPECT_EQ(wrong, 0U) << width << "x" << height;
    }
}

// #493: the image is reused, so each paint must show the newest picture, also
// after a size change.
TEST(DummyDisplayRaster, EachPictureReplacesTheOneBefore) {
    static_cast<void>(qt_app());
    CountingInputSink sink;
    aa::display::qt_adapter::ProjectionWidget widget(sink, VideoProfile{8, 6, 30});
    widget.resize(80, 60);
    testing::internal::CaptureStdout();
    std::uint64_t id = 0;
    std::vector<QColor> shown;
    for (const auto& [width, height, luma] : {std::tuple{8, 6, 40}, {8, 6, 200}, {16, 12, 90}}) {
        const auto bytes = static_cast<std::size_t>(width * height);
        std::vector<std::uint8_t> i420(bytes * 3 / 2, 128);
        std::fill_n(i420.begin(), bytes, static_cast<std::uint8_t>(luma));
        ++id;
        widget.on_frame(aa::consumer::DecodedFrame{id, id, id, static_cast<std::uint16_t>(width),
                                                   static_cast<std::uint16_t>(height), i420});
        shown.push_back(widget.grab().toImage().pixelColor(40, 50));
    }
    EXPECT_EQ(shown, (std::vector<QColor>{QColor(40, 40, 40), QColor(200, 200, 200), QColor(90, 90, 90)}));
    // One without usable pixels must not leave the last picture up.
    const auto show = [&](int width, int height, std::size_t bytes) {
        std::vector<std::uint8_t> i420(bytes, 128);
        std::fill_n(i420.begin(), std::min(bytes, static_cast<std::size_t>(width * height)), std::uint8_t{90});
        ++id;
        widget.on_frame(aa::consumer::DecodedFrame{id, id, id, static_cast<std::uint16_t>(width),
                                                   static_cast<std::uint16_t>(height), i420});
        return widget.grab().toImage().pixelColor(40, 50) == QColor(90, 90, 90);
    };
    for (const auto& [width, height, bytes] : {std::tuple{16, 12, 0U}, {16, 11, 264U}, {15, 12, 270U}}) {
        EXPECT_TRUE(show(16, 12, 288));
        EXPECT_FALSE(show(width, height, bytes)) << width << "x" << height;
    }
    static_cast<void>(testing::internal::GetCapturedStdout());
}

// Review of #351: odd stream margins from GetContentMarginsStatus. The pane
// that is drawn and the pane that touch maps to must be the same pixels, and
// margin pixels must not show on either path. The raster path is rendered
// here. The GPU window cannot be created in this harness, so its crop is
// checked as geometry: the upload window covers video_rect() and draws the
// same normalized source rectangle the raster path draws there.
TEST(DummyDisplayContractInput, OddStreamMarginsRenderAndMapTouchToTheSamePane) {
    // 8x6 stream, width margin 3 and height margin 1: the phone centres its
    // content, so 1 px left, 2 px right, 0 px top and 1 px bottom.
    const auto geometry = aa::display::effective_margins({{"width", "8"}, {"height", "6"}, {"top", "0"},
                                                          {"bottom", "0"}, {"left", "0"}, {"right", "0"},
                                                          {"width_margin", "3"}, {"height_margin", "1"}});
    ASSERT_TRUE(geometry);
    EXPECT_EQ(geometry->margins, (aa::config::ScreenInsets{0, 1, 1, 2}));
    EXPECT_FALSE(aa::display::effective_margins({{"width", "8"}, {"height", "6"}, {"top", "0"},
                                                 {"bottom", "0"}, {"left", "0"}, {"right", "0"},
                                                 {"width_margin", "8"}}));

    static_cast<void>(qt_app());
    CountingInputSink sink;
    aa::display::qt_adapter::ProjectionWidget widget(sink, VideoProfile{8, 6, 30});
    widget.resize(80, 60);
    widget.set_input_viewport(8, 6);
    widget.set_content_margins(*geometry);
    // Stream columns 1..5 and rows 0..4, at 10 widget pixels per stream pixel.
    ASSERT_EQ(widget.video_rect(), QRect(10, 0, 50, 50));
    // GPU: stream columns 1..5 and rows 0..4, scaled onto the 50x50 window.
    EXPECT_EQ(widget.upload_crop(), QRectF(1.0 / 8, 0, 5.0 / 8, 5.0 / 6));

    // Content is mid grey, the margin pixels white, so a missing crop shows.
    std::vector<std::uint8_t> i420(8 * 6 + 2 * 4 * 3, 128);
    for (int y = 0; y < 6; ++y) {
        for (int x = 0; x < 8; ++x) {
            if (x < 1 || x > 5 || y > 4) i420[static_cast<std::size_t>(y * 8 + x)] = 235;
        }
    }
    testing::internal::CaptureStdout();
    widget.on_frame(aa::consumer::DecodedFrame{1, 1, 1, 8, 6, i420});
    const auto image = widget.grab().toImage();
    static_cast<void>(testing::internal::GetCapturedStdout());
    for (const auto& outside : {QPoint{4, 25}, QPoint{65, 25}, QPoint{75, 25}, QPoint{35, 55}}) {
        EXPECT_EQ(image.pixelColor(outside), QColor(Qt::black)) << outside.x() << "," << outside.y();
    }
    for (const auto& inside : {QPoint{15, 5}, QPoint{35, 25}, QPoint{55, 45}}) {
        const auto colour = image.pixelColor(inside);
        EXPECT_GT(colour.red(), 60) << inside.x() << "," << inside.y();
        EXPECT_LT(colour.red(), 200) << inside.x() << "," << inside.y();
    }

    const auto mouse = [&widget](QEvent::Type type, QPointF at) {
        QMouseEvent event(type, at, at, Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(&widget, &event);
    };
    mouse(QEvent::MouseButtonPress, QPointF{9, 10});   // left stream margin
    mouse(QEvent::MouseButtonPress, QPointF{30, 55});  // bottom stream margin
    EXPECT_TRUE(sink.events.empty());
    mouse(QEvent::MouseButtonPress, QPointF{10, 0});
    mouse(QEvent::MouseButtonRelease, QPointF{59.9, 49.9});
    // Relative to the 5x5 content area, in the 8x6 input viewport.
    EXPECT_EQ(sink.events, (std::vector<aa::ipc::InputEvent>{
        TouchEvent{0, 0, TouchAction::down}, TouchEvent{4, 4, TouchAction::up}}));
}

// Review of #351: a 1920x1080 stream with a 360 px height margin leaves a
// 1920x720 pane. Neither path may show the 180 rows above and below it.
TEST(DummyDisplayContractInput, GpuClipKeepsOnlyThePaneOfATallStream) {
    const auto geometry = aa::display::effective_margins({{"width", "1920"}, {"height", "1080"}, {"top", "0"},
                                                          {"bottom", "0"}, {"left", "0"}, {"right", "0"},
                                                          {"height_margin", "360"}});
    ASSERT_TRUE(geometry);
    EXPECT_EQ(geometry->margins, (aa::config::ScreenInsets{180, 180, 0, 0}));
    static_cast<void>(qt_app());
    CountingInputSink sink;
    aa::display::qt_adapter::ProjectionWidget widget(sink, VideoProfile{1920, 1080, 30});
    widget.resize(960, 540);
    widget.set_content_margins(*geometry);
    EXPECT_EQ(widget.video_rect(), QRect(0, 90, 960, 360));
    EXPECT_EQ(widget.upload_crop(), QRectF(0, 180.0 / 1080, 1, 720.0 / 1080));
    widget.set_content_margins(std::nullopt);
    EXPECT_EQ(widget.video_rect(), QRect(0, 0, 960, 540));
    EXPECT_EQ(widget.upload_crop(), QRectF(0, 0, 1, 1));
}

// Review of #351 round 3: a 1280x720 stream fitted to 960x540 with a 3 px
// width margin. The pane starts at widget column 0 although the crop starts
// at stream column 1, so the GPU must scale the crop (not the frame) onto the
// pane, and clamp its samples to the crop: the first pane pixel samples
// column 1, as the raster path does, never margin column 0.
TEST(DummyDisplayContractInput, GpuCropStartsAtTheFirstContentColumnWhenScaledDown) {
    const auto geometry = aa::display::effective_margins({{"width", "1280"}, {"height", "720"}, {"top", "0"},
                                                          {"bottom", "0"}, {"left", "0"}, {"right", "0"},
                                                          {"width_margin", "3"}});
    ASSERT_TRUE(geometry);
    EXPECT_EQ(geometry->margins, (aa::config::ScreenInsets{0, 0, 1, 2}));
    static_cast<void>(qt_app());
    CountingInputSink sink;
    aa::display::qt_adapter::ProjectionWidget widget(sink, VideoProfile{1280, 720, 30});
    widget.resize(960, 540);
    widget.set_content_margins(*geometry);
    EXPECT_EQ(widget.video_rect(), QRect(0, 0, 958, 540));
    const auto crop = widget.upload_crop();
    EXPECT_EQ(crop, QRectF(1.0 / 1280, 0, 1277.0 / 1280, 1));
    // Luma samples: centres of columns 1 and 1277, the first and last content.
    using aa::display::quick_video::crop_clamp;
    const auto luma = crop_clamp(crop.x(), crop.width(), 1280);
    EXPECT_FLOAT_EQ(luma.min, 1.5F / 1280);
    EXPECT_FLOAT_EQ(luma.max, 1277.5F / 1280);
    // The left edge of the pane maps to the crop's left edge, inside column 1.
    EXPECT_GE(crop.x() * 1280, 1.0);
    // Chroma (640 texels): never the texel centre of margin column 0's pair.
    const auto chroma = crop_clamp(crop.x(), crop.width(), 640);
    EXPECT_GT(chroma.min, 0.5F / 640);
    EXPECT_LT(chroma.max, 639.5F / 640);
    // A crop under one texel collapses to its middle.
    const auto narrow = crop_clamp(0.5, 0.0001, 100);
    EXPECT_FLOAT_EQ(narrow.min, narrow.max);
}

// #355: the zero-copy texture filters NV12 chroma inside the driver. Scaled,
// its clamp keeps every sample between the centres of the first and last
// chroma samples the crop retains, for the frame's siting.
TEST(DummyDisplayContractInput, ZeroCopyClampKeepsFilteredChromaOffTheMargin) {
    using aa::display::quick_video::external_crop_clamp;
    // Chroma centres in luma x: 2k + 1 centred, 2k + 0.5 cosited.
    const auto px = [](float value) { return value * 1280; };
    // The 3 px width margin: columns 1..1277 of 1280 are content.
    const double start = 1.0 / 1280;
    const double length = 1277.0 / 1280;
    // Centred: samples at 1 and 1277 are retained; the luma inset binds left.
    const auto centred = external_crop_clamp(start, length, 1280, true, false);
    EXPECT_FLOAT_EQ(px(centred.min), 1.5F);
    EXPECT_FLOAT_EQ(px(centred.max), 1277.0F);
    // Cosited (the default left siting): 0.5 and 1278.5 lie in the margins.
    const auto cosited = external_crop_clamp(start, length, 1280, true, true);
    EXPECT_FLOAT_EQ(px(cosited.min), 2.5F);
    EXPECT_FLOAT_EQ(px(cosited.max), 1276.5F);
    // Review example: a 4 px right margin, left siting: 1276.5 is margin.
    EXPECT_FLOAT_EQ(px(external_crop_clamp(0, 1276.0 / 1280, 1280, true, true).max), 1274.5F);
    EXPECT_FLOAT_EQ(px(external_crop_clamp(0, 1276.0 / 1280, 1280, true, false).max), 1275.0F);
    // Review example: [1, 1277) centred keeps the half-pixel luma bounds.
    const auto odd = external_crop_clamp(start, 1276.0 / 1280, 1280, true, false);
    EXPECT_FLOAT_EQ(px(odd.min), 1.5F);
    EXPECT_FLOAT_EQ(px(odd.max), 1276.5F);
    // Drawn 1:1 (nearest): the luma clamp, unchanged.
    const auto exact = external_crop_clamp(start, length, 1280, false, true);
    EXPECT_FLOAT_EQ(px(exact.min), 1.5F);
    EXPECT_FLOAT_EQ(px(exact.max), 1277.5F);
    // An edge at the texture border keeps the luma inset.
    const auto whole = external_crop_clamp(0, 1, 720, true, true);
    EXPECT_FLOAT_EQ(whole.min, 0.5F / 720);
    EXPECT_FLOAT_EQ(whole.max, 719.5F / 720);
    // Vertical top-left siting moves the top and bottom edges too.
    const auto rows = external_crop_clamp(10.0 / 720, 700.0 / 720, 720, true, true);
    EXPECT_FLOAT_EQ(rows.min * 720, 10.5F);
    EXPECT_FLOAT_EQ(rows.max * 720, 708.5F);
    // A crop narrower than the retained samples collapses to its middle.
    const auto narrow = external_crop_clamp(0.5, 1.0 / 1280, 1280, true, false);
    EXPECT_FLOAT_EQ(narrow.min, narrow.max);
}

TEST(DummyDisplayContractInput, RequestedMarginsGoThroughTheMarginHookOnlyWhileProjecting) {
    qt_app();
    CountingInputSink sink;
    aa::display::qt_adapter::ProjectionWidget widget(sink, kCaps);
    widget.resize(1280, 720);
    using Geometry = aa::config::ContentMargins::Geometry;
    EXPECT_FALSE(widget.request_content_margins({360, 0, 0, 0}));

    using Reply = aa::display::qt_adapter::ProjectionWidget::MarginReply;
    std::vector<Geometry> requested;
    widget.set_margin_shortcuts([&](Geometry value) {
        requested.push_back(value);
        // The hook's answer reaches the caller unchanged.
        return value.margins.top ? Reply{Reply::Status::accepted, "pending"}
                                 : Reply{Reply::Status::refused, {}};
    });
    EXPECT_FALSE(widget.request_content_margins({360, 0, 0, 0}));
    EXPECT_TRUE(requested.empty());

    widget.set_status(DisplayState::projecting);
    const auto accepted = widget.request_content_margins({360, 0, 0, 0});
    ASSERT_TRUE(accepted);
    EXPECT_EQ(accepted->status, Reply::Status::accepted);
    EXPECT_EQ(accepted->outcome, "pending");
    const auto refused = widget.request_content_margins({0, 240, 640, 0});
    ASSERT_TRUE(refused);
    EXPECT_EQ(refused->status, Reply::Status::refused);
    EXPECT_EQ(requested, (std::vector<Geometry>{Geometry{{1280, 720}, {360, 0, 0, 0}},
                                                Geometry{{1280, 720}, {0, 240, 640, 0}}}));
}

TEST(DummyDisplayContractInput, MarginsCommandReportsRefusedAndDroppedRequests) {
    using Channel = aa::display::testcontrol::Channel;
    using Reply = aa::display::qt_adapter::ProjectionWidget::MarginReply;
    EXPECT_EQ(Channel::margins_reply_line(std::nullopt), R"({"event":"err","cmd":"margins"})");
    EXPECT_EQ(Channel::margins_reply_line(Reply{Reply::Status::refused, {}}),
              R"({"event":"err","cmd":"margins","reason":"invalid_args"})");
    EXPECT_EQ(Channel::margins_reply_line(Reply{Reply::Status::failed, {}}),
              R"({"event":"err","cmd":"margins","reason":"failed"})");
    EXPECT_EQ(Channel::margins_reply_line(Reply{Reply::Status::dropped, {}}),
              R"({"event":"dropped","cmd":"margins","reason":"pending"})");
    EXPECT_EQ(Channel::margins_reply_line(Reply{Reply::Status::accepted, "applied_live"}),
              R"({"event":"ok","cmd":"margins","outcome":"applied_live"})");
}

TEST(DummyDisplayContractInput, DescriptionCommandParsesFieldsAndReportsTheReceiverAnswer) {
    using Channel = aa::display::testcontrol::Channel;
    const auto fields = Channel::description_fields({"description", "density=240", "real_density=210"});
    ASSERT_TRUE(fields);
    EXPECT_EQ(*fields, (std::map<std::string, std::string>{{"density", "240"}, {"real_density", "210"}}));
    EXPECT_TRUE(Channel::description_fields({"description"}).value().empty());
    EXPECT_FALSE(Channel::description_fields({"description", "density"}));
    EXPECT_FALSE(Channel::description_fields({"description", "=1"}));
    EXPECT_FALSE(Channel::description_fields({"description", "density=1", "density=2"}));
    EXPECT_EQ(Channel::description_reply_line(std::nullopt), R"({"event":"err","cmd":"description"})");
    EXPECT_EQ(Channel::description_reply_line(aa::core::Result<void>{}), R"({"event":"ok","cmd":"description"})");
    EXPECT_EQ(Channel::description_reply_line(aa::core::Result<void>{aa::Error{aa::ErrorCode::invalid_argument}}),
              R"({"event":"err","cmd":"description","reason":"invalid_args"})");
    EXPECT_EQ(Channel::description_reply_line(
                  aa::core::Result<void>{aa::Error{aa::ErrorCode::trust_store_not_durable}}),
              R"({"event":"ok","cmd":"description","reason":"not_durable"})");
    EXPECT_EQ(Channel::description_reply_line(aa::core::Result<void>{aa::Error{aa::ErrorCode::transport_io}}),
              R"({"event":"err","cmd":"description","reason":"failed"})");
}

TEST(DummyDisplayContractInput, LostReleaseIsCancelledAndNeverPoisonsLaterGestures) {
    // Given: a projecting surface.
    qt_app();
    CountingInputSink sink;
    aa::display::qt_adapter::ProjectionWidget widget(sink, kCaps);
    widget.set_status(DisplayState::projecting);
    const auto mouse = [&widget](QEvent::Type type, QPointF at) {
        QMouseEvent event(type, at, at, Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(&widget, &event);
    };
    QFocusEvent focus_out(QEvent::FocusOut, Qt::ActiveWindowFocusReason);

    // When: a drag loses focus before its release, a later gesture runs
    // normally, another press arrives with no release before projection
    // stops, and a repeated press interrupts a gesture without a release.
    mouse(QEvent::MouseButtonPress, QPointF(10.0, 20.0));
    mouse(QEvent::MouseMove, QPointF(30.0, 40.0));
    QApplication::sendEvent(&widget, &focus_out);
    mouse(QEvent::MouseMove, QPointF(50.0, 60.0));
    mouse(QEvent::MouseButtonRelease, QPointF(50.0, 60.0));
    mouse(QEvent::MouseButtonPress, QPointF(100.0, 110.0));
    mouse(QEvent::MouseButtonRelease, QPointF(100.0, 110.0));
    mouse(QEvent::MouseButtonPress, QPointF(200.0, 210.0));
    widget.set_status(DisplayState::idle);
    widget.set_status(DisplayState::projecting);
    mouse(QEvent::MouseButtonPress, QPointF(300.0, 310.0));
    mouse(QEvent::MouseButtonPress, QPointF(400.0, 410.0));
    mouse(QEvent::MouseButtonRelease, QPointF(400.0, 410.0));

    // Then: every lost release becomes an "up" at the last delivered point,
    // stray post-cancel move/release events are dropped, and each new press
    // starts a fresh gesture.
    const std::vector<InputEvent> expected{
        TouchEvent{10, 20, TouchAction::down},   TouchEvent{30, 40, TouchAction::move},
        TouchEvent{30, 40, TouchAction::up},     TouchEvent{100, 110, TouchAction::down},
        TouchEvent{100, 110, TouchAction::up},   TouchEvent{200, 210, TouchAction::down},
        TouchEvent{200, 210, TouchAction::up},   TouchEvent{300, 310, TouchAction::down},
        TouchEvent{300, 310, TouchAction::up},   TouchEvent{400, 410, TouchAction::down},
        TouchEvent{400, 410, TouchAction::up},
    };
    EXPECT_EQ(sink.events, expected);
}

TEST(DummyDisplayContractRender, FpsReadingExpiresAfterPresentationStall) {
    // Given: a meter fed 30 fps presentations for just over one second.
    aa::display::qt_adapter::FpsMeter meter;
    constexpr std::int64_t kStart = 5'000'000'000;
    constexpr std::int64_t kPeriod = 1'000'000'000 / 30;
    EXPECT_FALSE(meter.reading(kStart).has_value());
    std::int64_t last = kStart;
    for (int index = 0; index <= 31; ++index) {
        last = kStart + index * kPeriod;
        meter.note(last);
    }

    // Then: the rate is reported while presentations are fresh...
    const auto fresh = meter.reading(last + kPeriod);
    ASSERT_TRUE(fresh.has_value());
    EXPECT_NEAR(*fresh, 30.0, 0.5);
    EXPECT_TRUE(meter.reading(last + aa::display::qt_adapter::FpsMeter::kStaleNs - 1).has_value());
    // ...expires once presentations stall...
    EXPECT_FALSE(meter.reading(last + aa::display::qt_adapter::FpsMeter::kStaleNs).has_value());
    // ...and a resumed stream starts a new window instead of averaging the stall in.
    const std::int64_t resumed = last + 10'000'000'000;
    meter.note(resumed);
    EXPECT_FALSE(meter.reading(resumed).has_value());
    for (int index = 1; index <= 31; ++index) {
        meter.note(resumed + index * kPeriod);
    }
    const auto after = meter.reading(resumed + 31 * kPeriod);
    ASSERT_TRUE(after.has_value());
    EXPECT_NEAR(*after, 30.0, 0.5);
}

TEST(DummyDisplayContractRender, ZeroCopyWindowUpdatesAreNotHeldBackUnlessTheOperatorSaysSo) {
    namespace pickup = aa::display::pickup;
    const QByteArray before = qgetenv(pickup::kIdleTimeVariable);
    const bool was_set = qEnvironmentVariableIsSet(pickup::kIdleTimeVariable);

    // Unset: no override until the path sets its own.
    qunsetenv(pickup::kIdleTimeVariable);
    EXPECT_EQ(pickup::configured_idle_ms(), std::nullopt);
    pickup::configure_zero_copy();
    EXPECT_EQ(qgetenv(pickup::kIdleTimeVariable), QByteArray("0"));
    EXPECT_EQ(pickup::configured_idle_ms(), 0);

    // An operator's value stays.
    qputenv(pickup::kIdleTimeVariable, "3");
    pickup::configure_zero_copy();
    EXPECT_EQ(pickup::configured_idle_ms(), 3);

    // So does one without a number, which is no override: nothing to report.
    for (const char* value : {"", "soon"}) {
        qputenv(pickup::kIdleTimeVariable, value);
        pickup::configure_zero_copy();
        EXPECT_EQ(qgetenv(pickup::kIdleTimeVariable), QByteArray(value));
        EXPECT_EQ(pickup::configured_idle_ms(), std::nullopt) << value;
    }

    if (was_set) {
        qputenv(pickup::kIdleTimeVariable, before);
    } else {
        qunsetenv(pickup::kIdleTimeVariable);
    }
}

TEST(DummyDisplayContractRender, PumpRunsAtQualifiedFiveMsPreciseCadence) {
    // Given: a timer configured exactly as the shipped display's video pump.
    qt_app();
    QTimer timer;
    aa::display::pump::configure(timer);

    // Then: it carries the #60-qualified 5 ms precise cadence (display
    // 802cd63e), never the coarse 30 ms pump that failed A/V at ~135 ms.
    EXPECT_EQ(aa::display::pump::kInterval, std::chrono::milliseconds{5});
    EXPECT_EQ(timer.intervalAsDuration(), std::chrono::milliseconds{5});
    EXPECT_EQ(timer.timerType(), Qt::PreciseTimer);
    EXPECT_FALSE(timer.isSingleShot());

    // When: the real event loop runs it for 300 ms.
    int ticks = 0;
    QObject::connect(&timer, &QTimer::timeout, [&ticks] { ++ticks; });
    QEventLoop loop;
    QTimer::singleShot(std::chrono::milliseconds{300}, Qt::PreciseTimer, &loop, &QEventLoop::quit);
    QElapsedTimer elapsed;
    elapsed.start();
    timer.start();
    loop.exec();
    timer.stop();

    // Then: it fires well above the 30 ms pump's ceiling (10 ticks per
    // 300 ms); a 5 ms pump yields about 60, so 24 leaves load headroom.
    ASSERT_GE(elapsed.elapsed(), 300);
    EXPECT_GE(ticks, 24) << "pump fired " << ticks << " times in " << elapsed.elapsed() << " ms";
}

TEST(DummyDisplayContractInput, ViewShortcutsStayLocal) {
    // Given: a display surface with the HUD shown by default.
    qt_app();
    CountingInputSink sink;
    aa::display::qt_adapter::ProjectionWidget widget(sink, kCaps);
    ASSERT_TRUE(widget.hud_visible());

    // When: F1 (HUD) and F11 (full screen) are pressed and released.
    for (const int key : {Qt::Key_F1, Qt::Key_F11}) {
        QKeyEvent press(QEvent::KeyPress, key, Qt::NoModifier);
        QKeyEvent release(QEvent::KeyRelease, key, Qt::NoModifier);
        QApplication::sendEvent(&widget, &press);
        QApplication::sendEvent(&widget, &release);
    }

    // Then: the HUD toggled and nothing reached the phone input seam.
    EXPECT_FALSE(widget.hud_visible());
    EXPECT_TRUE(sink.events.empty());
}

TEST(DummyDisplayContractAbsent, ReceiverAbsentShowsUnavailableWithoutStartingHelper) {
    // Given: a bus with NO receiver owning the contract name.
    qt_app();
    CountingInputSink sink;
    aa::display::qt_adapter::ProjectionWidget widget(sink, kCaps);
    auto client = ControlBusClient::connect();
    ASSERT_TRUE(client.has_value());
    const auto owner = client.value().receiver_owner();
    ASSERT_TRUE(owner.has_value());
    ASSERT_FALSE(owner.value().has_value());
    int helper_opens = 0;

    // When: the display attaches anyway.
    auto controller = DisplayController::attach(
        DisplayController::Deps{client.value(), counting_factory(&helper_opens,
                                                                 rejecting_factory()),
                                widget},
        test_config("Absent"));
    ASSERT_TRUE(controller.has_value());
    const auto started = controller.value().start_projection(
        aa::ipc::VideoSocketPath{"/tmp/aa-dummy-display-absent.sock"});
    widget.set_status(controller.value().state());

    // Then: the unavailable state is shown and NOTHING was started: no decode
    // helper, no video channel, and (the display has no helper/NetworkManager
    // code path at all) no AP.
    EXPECT_EQ(controller.value().state(), DisplayState::unavailable);
    EXPECT_FALSE(controller.value().attached_to(BusName{":1.99"}));
    EXPECT_FALSE(started.has_value());
    EXPECT_EQ(started.error().code(), ErrorCode::session_illegal_transition);
    EXPECT_EQ(helper_opens, 0);
    EXPECT_FALSE(controller.value().helper_started());
    EXPECT_EQ(controller.value().frames_presented(), 0U);
    EXPECT_EQ(widget.status_text(), QStringLiteral("unavailable"));
}

TEST(DummyDisplayContractIdle, IdleOwnerCleanupTearsDownAbandonedConsumer) {
    // Given: a projecting consumer whose connection then dies abruptly, and
    // an observer that only listens (so no lookup-on-use call can reconcile).
    auto service = ServiceHarness::start();
    ASSERT_NE(service, nullptr);
    {
        auto consumer = ControlBusClient::connect();
        ASSERT_TRUE(consumer.has_value());
        const auto registered =
            consumer.value().register_consumer(BusName{"org.custom.DummyDisplayTestIdle"});
        ASSERT_TRUE(registered.has_value());
        ASSERT_TRUE(consumer.value().start_projection().has_value());
    }
    auto observer = ControlBusClient::connect();
    ASSERT_TRUE(observer.has_value());

    // When: the runtime idles (cycle windows expire with no traffic and the
    // runtime calls refresh_consumer_owner() per its documented contract).
    bool owner_lost = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{15};
    while (std::chrono::steady_clock::now() < deadline && !owner_lost) {
        auto signal = observer.value().wait_signal(Milliseconds{100});
        if (signal.has_value() && signal.value().member == "DiagnosticEvent" &&
            signal.value().event == "consumer_owner_lost") {
            owner_lost = true;
        }
    }
    const auto cleared = observer.value().get_state();

    // Then: the teardown happened via the idle refresh (nothing else was
    // calling the service), exactly as the documented contract states, and a
    // fresh consumer can register.
    EXPECT_TRUE(owner_lost);
    ASSERT_TRUE(cleared.has_value());
    EXPECT_EQ(cleared.value().consumer, aa::core::ConsumerId{});
    EXPECT_GT(service->service->idle_refreshes(), 0U);
    auto successor = ControlBusClient::connect();
    ASSERT_TRUE(successor.has_value());
    const auto again =
        successor.value().register_consumer(BusName{"org.custom.DummyDisplayTestIdle2"});
    EXPECT_TRUE(again.has_value());
}

TEST(DummyDisplayTestLocation, MovesOnlyWhenAsked) {
    aa::display::testcontrol::TestLocation still;
    (void)still.next(1000);
    EXPECT_EQ(still.next(6000), (std::map<std::string, std::string>{
        {"monotonic_ms", "6000"}, {"latitude_e7", "400000000"}, {"longitude_e7", "-750000000"},
        {"accuracy_mm", "5000"}, {"speed_mm_s", "0"}}));
    aa::display::testcontrol::TestLocation moving{.moving = true};
    EXPECT_EQ(moving.next(1000).at("latitude_e7"), "400000000");
    const auto fix = moving.next(11000);
    EXPECT_EQ(fix.at("latitude_e7"), "400013470"); // 150 m north
    EXPECT_EQ(fix.at("speed_mm_s"), "15000");
    EXPECT_EQ(fix.at("bearing_e6"), "0");
}

TEST(DummyDisplayContractAutostart, TestOnlyGateRunsAndRefusesWithoutMarker) {
    // Given: the TEST-ONLY autostart gate (never a production autostart).
    EXPECT_FALSE(is_test_only(TestOnlyAutostart{}));
    EXPECT_TRUE(is_test_only(TestOnlyAutostart{TestOnlyAutostart::kMarker, {}}));
    qt_app();
    CountingInputSink sink;
    aa::display::qt_adapter::ProjectionWidget widget(sink, kCaps);
    auto client = ControlBusClient::connect();
    ASSERT_TRUE(client.has_value());
    RecordingFrameTarget frames{};

    // When: the gate is presented without its exact test-only marker.
    auto refused = attach_test_only_autostart(
        TestOnlyAutostart{std::string_view{"production"}, {}},
        DisplayController::Deps{client.value(), rejecting_factory(), frames},
        test_config("AutostartNo"));
    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error().code(), ErrorCode::invalid_argument);

    // When: the gate is presented correctly against a live receiver.
    auto service = ServiceHarness::start();
    ASSERT_NE(service, nullptr);
    const auto runtime = private_runtime_dir();
    ASSERT_FALSE(runtime.empty());
    const auto socket = aa::ipc::video_socket_path_in(runtime);
    auto server = aa::ipc::VideoServer::listen(
        socket, aa::ipc::VideoServerOptions{{}, aa::ipc::current_uid()});
    ASSERT_TRUE(server.has_value());
    std::atomic<bool> release_holder{false};
    std::thread holder([&] {
        auto producer = server.value().accept_consumer(Milliseconds{10000});
        if (!producer.has_value()) {
            return;
        }
        while (!release_holder.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds{20});
        }
        producer.value().close();
    });
    ThreadGuard holder_guard(holder);
    int helper_opens = 0;
    bool seeded_before_start = false;
    TestOnlyAutostart gate{TestOnlyAutostart::kMarker, socket};
    gate.before_start = [&](ControlBusClient& registered) -> aa::core::Result<void> {
        auto seeded = aa::display::testcontrol::TestLocation{}.start(registered);
        const auto state = registered.get_state();
        auto& source = service->service->service().location();
        seeded_before_start = seeded && state && state.value().projection == ProjectionState::stopped &&
                              source.declared() && source.current().has_value();
        return seeded;
    };
    auto started = attach_test_only_autostart(
        gate,
        DisplayController::Deps{client.value(), counting_factory(&helper_opens,
                                                                 helper_decode_sessions()),
                                widget},
        test_config("AutostartYes"));

    // Then: the display comes up end-to-end (registered, projecting, helper
    // started) - and only through this explicitly test-only gate.
    ASSERT_TRUE(started.has_value()) << "test-only autostart failed";
    EXPECT_TRUE(seeded_before_start);
    EXPECT_EQ(started.value().state(), DisplayState::projecting);
    EXPECT_TRUE(started.value().helper_started());
    EXPECT_EQ(helper_opens, 1);
    started.value().shutdown();
    release_holder.store(true);
}

namespace {

class RecordingControl final : public ProjectionControl {
public:
    void on_start_projection() override { ++starts; }
    void on_stop_projection() override { ++stops; }

    int starts{0};
    int stops{0};
};

} // namespace

TEST(DummyDisplayContractControl, ShortcutKeysDriveStartStopWithoutAutostart) {
    // Given: a live service export and a display attached WITHOUT the
    // test-only autostart gate, with the widget's control seam wired.
    auto service = ServiceHarness::start();
    ASSERT_NE(service, nullptr);
    auto client = ControlBusClient::connect();
    ASSERT_TRUE(client.has_value());
    qt_app();
    CountingInputSink sink;
    aa::display::qt_adapter::ProjectionWidget widget(sink, kCaps);
    RecordingFrameTarget frames{};
    auto controller = DisplayController::attach(
        DisplayController::Deps{client.value(), rejecting_factory(), frames},
        test_config("Shortcut"));
    ASSERT_TRUE(controller.has_value());
    RecordingControl control{};
    widget.set_projection_control(&control);

    // When: the F5/F6 shortcut keys hit the widget's real key path.
    QKeyEvent start_press(QEvent::KeyPress, Qt::Key_F5, Qt::NoModifier);
    QKeyEvent start_release(QEvent::KeyRelease, Qt::Key_F5, Qt::NoModifier);
    QApplication::sendEvent(&widget, &start_press);
    QApplication::sendEvent(&widget, &start_release);
    QKeyEvent stop_press(QEvent::KeyPress, Qt::Key_F6, Qt::NoModifier);
    QKeyEvent stop_release(QEvent::KeyRelease, Qt::Key_F6, Qt::NoModifier);
    QApplication::sendEvent(&widget, &stop_press);
    QApplication::sendEvent(&widget, &stop_release);

    // Then: each shortcut invoked its control exactly once and no input
    // leaked to the phone seam from the control keys themselves.
    EXPECT_EQ(control.starts, 1);
    EXPECT_EQ(control.stops, 1);
    EXPECT_EQ(sink.events.size(), 0U);
    EXPECT_EQ(controller.value().state(), DisplayState::idle);
}

TEST(DummyDisplayContractInput, WidgetEventsTraverseInputSocketToEndpointNormalized) {
    // Given: a receiver-side input endpoint (the todo-26 seam) listening on
    // the real input socket and the widget's sink wired to the socket sender.
    const auto runtime = private_runtime_dir();
    ASSERT_FALSE(runtime.empty());
    const auto path = aa::ipc::input_socket_path_in(runtime);
    auto server = aa::ipc::InputServer::listen(path, aa::ipc::InputServerOptions{aa::ipc::current_uid()});
    ASSERT_TRUE(server);
    aa::ipc::InputSender sender;
    sender.attach(path, aa::ipc::current_uid());

    qt_app();
    aa::display::qt_adapter::ProjectionWidget widget(sender, kCaps);
    QKeyEvent up_press(QEvent::KeyPress, Qt::Key_Up, Qt::NoModifier);
    QKeyEvent up_release(QEvent::KeyRelease, Qt::Key_Up, Qt::NoModifier);
    QKeyEvent key_a(QEvent::KeyPress, Qt::Key_A, Qt::NoModifier);
    QMouseEvent down_press(QEvent::MouseButtonPress, QPointF(10.5, 20.5), QPointF(10.5, 20.5),
                           Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
    QMouseEvent drag(QEvent::MouseMove, QPointF(40.0, 50.0), QPointF(40.0, 50.0), Qt::LeftButton,
                     Qt::LeftButton, Qt::NoModifier);
    QMouseEvent up(QEvent::MouseButtonRelease, QPointF(40.0, 50.0), QPointF(40.0, 50.0),
                   Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);

    // When: keyboard/D-pad and mouse input hit the Qt surface.
    QApplication::sendEvent(&widget, &up_press);
    QApplication::sendEvent(&widget, &up_release);
    QApplication::sendEvent(&widget, &key_a);
    QApplication::sendEvent(&widget, &down_press);
    QApplication::sendEvent(&widget, &drag);
    QApplication::sendEvent(&widget, &up);
    ASSERT_EQ(sender.sent(), 6U);

    auto endpoint = server.value().accept_sender(Milliseconds{2000});
    ASSERT_TRUE(endpoint);

    // Then: the normalized events arrived at the receiver-side endpoint over
    // the real socket - the transport todo 26 consumes.
    const auto expect = [&endpoint](const InputEvent& wanted) {
        auto got = endpoint.value().receive(Milliseconds{2000});
        ASSERT_TRUE(got) << "endpoint missed a normalized event";
        EXPECT_EQ(got.value(), wanted);
    };
    expect(InputEvent{KeyEvent{19, true}});
    expect(InputEvent{KeyEvent{19, false}});
    expect(InputEvent{KeyEvent{29, true}});
    expect(InputEvent{TouchEvent{10, 20, TouchAction::down}});
    expect(InputEvent{TouchEvent{40, 50, TouchAction::move}});
    expect(InputEvent{TouchEvent{40, 50, TouchAction::up}});
    EXPECT_EQ(sender.dropped(), 0U);
    server.value().close();
    ::rmdir(runtime.c_str());
}

// ---------------------------------------------------------------------------
// Stop-recovery regressions (PR #36 fix round). The tests below drive the
// failed-stop decision table through a TEST-ONLY scripted contract receiver:
// a raw BusConnection owning the REAL contract name on the private
// dbus-run-session bus, answering the wire contract via read_message() /
// send_reply() (daemon-stamped sender/serial preserved, non-call traffic
// skipped, teardown bounded). Together with a recording DecodeSession and a
// real video socket this exercises every failure shape - no production mock
// interface exists or is added.
namespace {

namespace bus = aa::ipc::dbus_adapter;
using aa::ipc::OutboundReply;
using aa::ipc::StateSnapshot;

// One scripted answer for a contract member. `ok` carries the member's
// payload (RegisterConsumer id / GetState snapshot), `error` is a typed error
// reply, `withhold` reads the call and never answers (the client sees the
// real BusIo read timeout) and `malformed` returns a wire-valid method return
// with trailing body bytes past the contract's declared reply payload.
struct ScriptedReply final {
    enum class Kind { ok, error, withhold, malformed } kind{Kind::ok};
    std::string error_name{"org.custom.AndroidAutoReceiver1.Error.IllegalTransition"};
    std::uint64_t consumer{1};
    bool projecting{true};
};

// TEST-ONLY scripted receiver: per-member reply scripts (steps are consumed
// in order, the last step repeats) plus a call log so tests can prove what
// did and did not reach the receiver.
class ScriptedReceiver final {
public:
    using Script = std::map<std::string, std::vector<ScriptedReply>>;

    static std::unique_ptr<ScriptedReceiver> start(Script script) {
        auto receiver = std::unique_ptr<ScriptedReceiver>(new ScriptedReceiver(std::move(script)));
        auto connected = bus::BusConnection::connect_session();
        if (!connected.has_value()) {
            return nullptr;
        }
        receiver->connection_.emplace(std::move(connected.value()));
        const auto owned = receiver->connection_->request_name(
            BusName{std::string{aa::ipc::kContractBusName}});
        if (!owned.has_value()) {
            return nullptr;
        }
        receiver->worker_ = std::thread([ptr = receiver.get()] { ptr->run(); });
        return receiver;
    }

    ~ScriptedReceiver() {
        running_.store(false);
        if (worker_.joinable()) {
            worker_.join();
        }
        if (connection_.has_value()) {
            static_cast<void>(
                connection_->release_name(BusName{std::string{aa::ipc::kContractBusName}}));
            connection_.reset();
        }
    }

    ScriptedReceiver(const ScriptedReceiver&) = delete;
    ScriptedReceiver& operator=(const ScriptedReceiver&) = delete;

    [[nodiscard]] std::vector<std::string> calls() const {
        const std::lock_guard<std::mutex> lock(mutex_);
        return calls_;
    }

    [[nodiscard]] std::size_t count_calls(const std::string& member) const {
        const std::lock_guard<std::mutex> lock(mutex_);
        return static_cast<std::size_t>(std::count(calls_.begin(), calls_.end(), member));
    }

private:
    explicit ScriptedReceiver(Script script) : script_(std::move(script)) {}

    static ScriptedReply default_reply(const std::string& member) {
        ScriptedReply reply{};
        if (member == "RegisterConsumer") {
            reply.consumer = 1;
        }
        return reply;
    }

    ScriptedReply next_reply(const std::string& member) {
        const std::lock_guard<std::mutex> lock(mutex_);
        const auto found = script_.find(member);
        if (found == script_.end() || found->second.empty()) {
            return default_reply(member);
        }
        auto& steps = found->second;
        const std::size_t index = std::min(next_[member], steps.size() - 1);
        ++next_[member];
        return steps[index];
    }

    void handle(const bus::ParsedMessage& message) {
        const ScriptedReply reply = next_reply(message.member);
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            calls_.push_back(message.member);
        }
        switch (reply.kind) {
        case ScriptedReply::Kind::withhold:
            return;
        case ScriptedReply::Kind::malformed: {
            // Wire-VALID but contract-malformed: the signature covers the
            // trailing bytes so the daemon relays the reply, while the
            // client's strict registration parse must reject the trailing
            // content past the declared "t" payload.
            bus::MessageWriter writer;
            writer.reply_serial(message.serial).destination(message.sender).body_signature("tu");
            writer.put_u64(reply.consumer).put_u32(0x2A2A2A2A);
            static_cast<void>(connection_->send_message(bus::MessageType::method_return, writer));
            return;
        }
        case ScriptedReply::Kind::error: {
            OutboundReply out{};
            out.is_error = true;
            out.error_name = reply.error_name;
            out.body = std::string{"scripted rejection"};
            static_cast<void>(
                connection_->send_reply(message.serial, BusName{message.sender}, out));
            return;
        }
        case ScriptedReply::Kind::ok: {
            OutboundReply out{};
            if (message.member == "RegisterConsumer") {
                out.body = reply.consumer;
            } else if (message.member == "GetState") {
                out.body = StateSnapshot{
                    reply.projecting ? ProjectionState::projecting : ProjectionState::stopped,
                    aa::core::ConsumerId{reply.consumer}};
            }
            static_cast<void>(
                connection_->send_reply(message.serial, BusName{message.sender}, out));
            return;
        }
        }
    }

    void run() {
        while (running_.load()) {
            // Fast-wakeup poll: bounded teardown without touching the
            // production read timeout; read_message() still owns framing.
            ::pollfd descriptor{connection_->native_handle(), POLLIN, 0};
            const int ready = ::poll(&descriptor, 1, 100);
            if (!running_.load()) {
                break;
            }
            if (ready <= 0) {
                continue;
            }
            auto message = connection_->read_message();
            if (!message.has_value()) {
                if (message.error().code() == ErrorCode::transport_message_dropped) {
                    continue;
                }
                break;
            }
            if (message.value().type != bus::MessageType::method_call) {
                continue;
            }
            handle(message.value());
        }
    }

    Script script_{};
    std::map<std::string, std::size_t> next_{};
    std::vector<std::string> calls_{};
    mutable std::mutex mutex_{};
    std::optional<bus::BusConnection> connection_{};
    std::atomic<bool> running_{true};
    std::thread worker_{};
};

// Recording DecodeSession: counts every seam call so "session not closed" and
// "closed exactly once" are directly assertable.
class RecordingSession final : public DecodeSession {
public:
    RecordingSession(int* opens, int* closes, int* submits, int* eofs)
        : opens_(opens), closes_(closes), submits_(submits), eofs_(eofs) {}

    [[nodiscard]] aa::core::Result<void> submit(const aa::ipc::VideoAccessUnit&) override {
        ++*submits_;
        return {};
    }
    [[nodiscard]] aa::core::Result<void> end_of_stream() override {
        ++*eofs_;
        return {};
    }
    [[nodiscard]] aa::core::Result<std::size_t> pump(Milliseconds) override {
        return std::size_t{0};
    }
    void close() noexcept override { ++*closes_; }

private:
    int* opens_;
    int* closes_;
    int* submits_;
    int* eofs_;
};

struct BackpressureDecoderState final {
    int queue_full_rejections{0};
    std::optional<ErrorCode> next_rejection{};
    std::optional<ErrorCode> next_open_error{};
    std::size_t pumps{0};
    std::size_t closes{0};
    std::size_t live_sessions{0};
    std::size_t eofs{0};
    aa::consumer::DecodeReport report{};
    std::vector<aa::consumer::DecodeConfig> opened_configs{};
    std::vector<aa::ipc::VideoAccessUnit> submissions{};
    std::vector<aa::ipc::VideoAccessUnit> accepted{};
};

// A deterministic decoder: byte backlog rejects every submission until pump()
// drains one rejection. All attempts are recorded, but only successful
// submissions enter accepted, making loss and duplicate delivery observable.
class BackpressureSession final : public DecodeSession {
public:
    explicit BackpressureSession(BackpressureDecoderState& state) : state_(state) {
        ++state_.live_sessions;
    }
    ~BackpressureSession() override { --state_.live_sessions; }

    [[nodiscard]] aa::core::Result<void> submit(
        const aa::ipc::VideoAccessUnit& unit) override {
        state_.submissions.push_back(unit);
        if (state_.next_rejection.has_value()) {
            const auto code = state_.next_rejection.value();
            state_.next_rejection.reset();
            return aa::Error{code};
        }
        if (state_.queue_full_rejections > 0) {
            return aa::Error{ErrorCode::ipc_queue_full};
        }
        state_.accepted.push_back(unit);
        return {};
    }
    [[nodiscard]] aa::core::Result<void> end_of_stream() override {
        ++state_.eofs;
        return {};
    }
    [[nodiscard]] aa::core::Result<std::size_t> pump(Milliseconds) override {
        ++state_.pumps;
        if (state_.queue_full_rejections > 0) {
            --state_.queue_full_rejections;
        }
        return std::size_t{0};
    }
    [[nodiscard]] const aa::consumer::DecodeReport& report() const noexcept override {
        return state_.report;
    }
    void close() noexcept override { ++state_.closes; }

private:
    BackpressureDecoderState& state_;
};

DecodeSessionFactory backpressure_factory(BackpressureDecoderState& state) {
    return [&state](const aa::consumer::DecodeConfig& config)
               -> aa::core::Result<std::unique_ptr<DecodeSession>> {
        state.opened_configs.push_back(config);
        if (auto error = std::exchange(state.next_open_error, {})) { return aa::Error{*error}; }
        return std::unique_ptr<DecodeSession>(std::make_unique<BackpressureSession>(state));
    };
}

class BackpressureFixture final {
public:
    BackpressureFixture() = default;
    ~BackpressureFixture() {
        if (feeder.joinable()) {
            feeder.join();
        }
        if (controller.has_value()) {
            controller->shutdown();
        }
        if (server.has_value()) {
            server->close();
        }
        if (!runtime.empty()) {
            ::rmdir(runtime.c_str());
        }
    }

    [[nodiscard]] bool attach(
        const std::string& suffix, aa::ipc::NegotiatedLimits limits = {},
        std::function<void(const std::string&)> on_diagnostic = {},
        std::function<std::chrono::steady_clock::time_point()> clock = {}) {
        service = ServiceHarness::start();
        if (!service) {
            return false;
        }
        auto connected = ControlBusClient::connect();
        if (!connected.has_value()) {
            return false;
        }
        client.emplace(std::move(connected.value()));
        auto config = test_config(suffix);
        config.on_diagnostic = std::move(on_diagnostic);
        config.clock = std::move(clock);
        auto attached = DisplayController::attach(
            DisplayController::Deps{client.value(), backpressure_factory(decoder), frames},
            std::move(config));
        if (!attached.has_value()) {
            return false;
        }
        controller.emplace(std::move(attached.value()));
        runtime = private_runtime_dir();
        if (runtime.empty()) {
            return false;
        }
        socket = aa::ipc::video_socket_path_in(runtime);
        auto listening = aa::ipc::VideoServer::listen(
            socket, aa::ipc::VideoServerOptions{limits, aa::ipc::current_uid()});
        if (!listening.has_value()) {
            return false;
        }
        server.emplace(std::move(listening.value()));
        return true;
    }

    [[nodiscard]] bool start(const std::vector<aa::ipc::VideoAccessUnit>& units,
                             bool keep_open = false) {
        feeder = std::thread([this, units, keep_open] {
            auto producer = server->accept_consumer(Milliseconds{10000});
            if (!producer.has_value()) {
                feeder_ok.store(false);
                return;
            }
            for (const auto& unit : units) {
                auto sent = producer.value().send_access_unit(aa::ipc::VideoSendRequest{
                    unit.frame, unit.timestamp_ns, unit.idr, unit.payload, unit.profile});
                if (!sent.has_value()) {
                    feeder_ok.store(false);
                    return;
                }
            }
            if (keep_open) {
                live_producer.emplace(std::move(producer.value()));
            } else {
                producer.value().close();
            }
        });
        return controller->start_projection(socket).has_value();
    }

    [[nodiscard]] bool finish_feeding() {
        if (feeder.joinable()) {
            feeder.join();
        }
        return feeder_ok.load();
    }

    // Only read by the test after finish_feeding() joins the handshake thread.
    std::optional<aa::ipc::VideoProducer> live_producer{};
    BackpressureDecoderState decoder{};
    RecordingFrameTarget frames{};
    std::unique_ptr<ServiceHarness> service{};
    std::optional<ControlBusClient> client{};
    std::optional<DisplayController> controller{};
    std::string runtime{};
    aa::ipc::VideoSocketPath socket{};
    std::optional<aa::ipc::VideoServer> server{};
    std::thread feeder{};
    std::atomic<bool> feeder_ok{true};

    BackpressureFixture(const BackpressureFixture&) = delete;
    BackpressureFixture& operator=(const BackpressureFixture&) = delete;
};

// Real video socket endpoint: start_projection() must connect the production
// video path, so the tests serve a real SOCK_SEQPACKET channel (one consumer).
class VideoEndpoint final {
public:
    VideoEndpoint() {
        runtime_ = private_runtime_dir();
        socket_ = aa::ipc::video_socket_path_in(runtime_);
        auto server = aa::ipc::VideoServer::listen(
            socket_, aa::ipc::VideoServerOptions{{}, aa::ipc::current_uid()});
        if (!server.has_value()) {
            return;
        }
        server_.emplace(std::move(server.value()));
        holder_ = std::thread([this] {
            while (running_.load()) {
                auto producer = server_->accept_consumer(Milliseconds{200});
                if (!producer.has_value()) {
                    continue;
                }
                while (running_.load()) {
                    std::this_thread::sleep_for(std::chrono::milliseconds{10});
                }
                producer.value().close();
            }
        });
    }

    ~VideoEndpoint() {
        running_.store(false);
        if (holder_.joinable()) {
            holder_.join();
        }
        if (server_.has_value()) {
            server_->close();
        }
        if (!runtime_.empty()) {
            ::rmdir(runtime_.c_str());
        }
    }

    VideoEndpoint(const VideoEndpoint&) = delete;
    VideoEndpoint& operator=(const VideoEndpoint&) = delete;

    [[nodiscard]] bool ready() const { return server_.has_value(); }
    [[nodiscard]] const aa::ipc::VideoSocketPath& socket() const { return socket_; }

private:
    std::string runtime_{};
    aa::ipc::VideoSocketPath socket_{};
    std::optional<aa::ipc::VideoServer> server_{};
    std::atomic<bool> running_{true};
    std::thread holder_{};
};

// Common bring-up: scripted receiver + real client + real video socket +
// recording decode factory, attached but not started.
class StopFixture final {
public:
    static std::unique_ptr<StopFixture> bring_up(const ScriptedReceiver::Script& script,
                                                 const std::string& suffix,
                                                 bool fail_decode = false) {
        auto fixture = std::unique_ptr<StopFixture>(new StopFixture());
        fixture->fail_decode_ = fail_decode;
        fixture->receiver = ScriptedReceiver::start(script);
        if (!fixture->receiver) {
            return nullptr;
        }
        auto client = ControlBusClient::connect();
        if (!client.has_value()) {
            return nullptr;
        }
        fixture->client = std::make_unique<ControlBusClient>(std::move(client.value()));
        fixture->video = std::make_unique<VideoEndpoint>();
        if (!fixture->video->ready()) {
            return nullptr;
        }
        DisplayController::Deps deps{*fixture->client, fixture->recording_factory(),
                                     fixture->frames};
        auto controller = DisplayController::attach(std::move(deps), test_config(suffix));
        if (!controller.has_value()) {
            return nullptr;
        }
        fixture->controller.emplace(std::move(controller.value()));
        return fixture;
    }

    [[nodiscard]] DisplayController& display() { return controller.value(); }
    [[nodiscard]] const aa::ipc::VideoSocketPath& socket() const { return video->socket(); }

    std::unique_ptr<ScriptedReceiver> receiver{};
    std::unique_ptr<ControlBusClient> client{};
    std::unique_ptr<VideoEndpoint> video{};
    RecordingFrameTarget frames{};
    int opens{0};
    int closes{0};
    int submits{0};
    int eofs{0};

private:
    StopFixture() = default;

    [[nodiscard]] DecodeSessionFactory recording_factory() {
        if (fail_decode_) {
            return [opens = &opens](const aa::consumer::DecodeConfig&)
                       -> aa::core::Result<std::unique_ptr<DecodeSession>> {
                ++*opens;
                return aa::Error{ErrorCode::channel_decode_unavailable};
            };
        }
        return [opens = &opens, closes = &closes, submits = &submits, eofs = &eofs](
                   const aa::consumer::DecodeConfig&)
                   -> aa::core::Result<std::unique_ptr<DecodeSession>> {
            ++*opens;
            return std::unique_ptr<DecodeSession>(
                std::make_unique<RecordingSession>(opens, closes, submits, eofs));
        };
    }

    bool fail_decode_{false};
    std::optional<DisplayController> controller{};
};

class ReportSession final : public DecodeSession {
public:
    explicit ReportSession(aa::consumer::DecodeReport& report) : report_(report) {}

    [[nodiscard]] aa::core::Result<void> submit(const aa::ipc::VideoAccessUnit&) override {
        return {};
    }
    [[nodiscard]] aa::core::Result<void> end_of_stream() override { return {}; }
    [[nodiscard]] aa::core::Result<std::size_t> pump(Milliseconds) override {
        return std::size_t{0};
    }
    [[nodiscard]] const aa::consumer::DecodeReport& report() const noexcept override {
        return report_;
    }
    void close() noexcept override {}

private:
    aa::consumer::DecodeReport& report_;
};

} // namespace

TEST(DummyDisplayContractRender, DecodeLossSessionFlushesPendingTotalOnStopAndResetsOnRestart) {
    ScriptedReceiver::Script script{};
    script["StartProjection"] = {ScriptedReply{.kind = ScriptedReply::Kind::ok}};
    script["StopProjection"] = {ScriptedReply{.kind = ScriptedReply::Kind::ok}};
    auto receiver = ScriptedReceiver::start(script);
    ASSERT_NE(receiver, nullptr);
    auto client = ControlBusClient::connect();
    ASSERT_TRUE(client.has_value());
    VideoEndpoint video_a;
    VideoEndpoint video_b;
    ASSERT_TRUE(video_a.ready());
    ASSERT_TRUE(video_b.ready());

    DecodeLossTelemetry decode_loss;
    std::vector<std::string> emitted;
    auto record = [&](std::string line) { emitted.push_back(std::move(line)); };
    aa::consumer::DecodeReport report_a;
    aa::consumer::DecodeReport report_b;
    int session_index = 0;
    auto factory = [&](const aa::consumer::DecodeConfig&)
        -> aa::core::Result<std::unique_ptr<DecodeSession>> {
        auto& report = (session_index++ == 0) ? report_a : report_b;
        for (auto& line : decode_loss.begin_session()) {
            record(std::move(line));
        }
        return std::unique_ptr<DecodeSession>(std::make_unique<LossReportingDecodeSession>(
            std::make_unique<ReportSession>(report), decode_loss, record));
    };

    RecordingFrameTarget frames;
    auto controller = DisplayController::attach(
        DisplayController::Deps{client.value(), factory, frames},
        test_config("LossStopRestart"));
    ASSERT_TRUE(controller.has_value());

    // Session A: emits expiry count 1, then reaches count 2 inside the 1s window (suppressed).
    ASSERT_TRUE(controller.value().start_projection(video_a.socket()).has_value());
    report_a.frames_lost_retention = 1;
    ASSERT_TRUE(controller.value().pump(Milliseconds{0}).has_value());
    for (auto& line : decode_loss.observe(controller.value().decode_report(),
                                          DecodeLossTelemetry::Clock::now())) {
        record(std::move(line));
    }
    ASSERT_EQ(emitted.size(), 1U);
    EXPECT_EQ(
        emitted[0],
        "{\"event\":\"decode_loss\",\"reason\":\"expiry\",\"count\":1,\"awaiting_idr\":false}");

    report_a.frames_lost_retention = 2;
    ASSERT_TRUE(controller.value().pump(Milliseconds{0}).has_value());
    for (auto& line : decode_loss.observe(controller.value().decode_report(),
                                          DecodeLossTelemetry::Clock::now())) {
        record(std::move(line));
    }
    ASSERT_EQ(emitted.size(), 1U);

    // Stopping projection tears down Session A and flushes pending count 2 once before reset.
    ASSERT_TRUE(controller.value().stop_projection().has_value());
    ASSERT_EQ(emitted.size(), 2U);
    EXPECT_EQ(
        emitted[1],
        "{\"event\":\"decode_loss\",\"reason\":\"expiry\",\"count\":2,\"awaiting_idr\":false}");

    // Starting Session B does not re-emit Session A's total and starts from zero.
    ASSERT_TRUE(controller.value().start_projection(video_b.socket()).has_value());
    EXPECT_EQ(emitted.size(), 2U);
    report_b.frames_lost_retention = 1;
    ASSERT_TRUE(controller.value().pump(Milliseconds{0}).has_value());
    for (auto& line : decode_loss.observe(controller.value().decode_report(),
                                          DecodeLossTelemetry::Clock::now())) {
        record(std::move(line));
    }
    ASSERT_EQ(emitted.size(), 3U);
    EXPECT_EQ(
        emitted[2],
        "{\"event\":\"decode_loss\",\"reason\":\"expiry\",\"count\":1,\"awaiting_idr\":false}");

    controller.value().shutdown();
    EXPECT_EQ(emitted.size(), 3U);
}

// Issue #76: the two counters that are not pump notices still reach
// telemetry: non-IDR AUs discarded while awaiting the recovery IDR, and
// accepted AUs a close() strands. Close runs BEFORE the teardown flush, so a
// count that close() itself produces is emitted, not dropped with the session.
class ClosingReportSession final : public DecodeSession {
public:
    ClosingReportSession(aa::consumer::DecodeReport& report, std::uint64_t stranded)
        : report_(report), stranded_(stranded) {}

    [[nodiscard]] aa::core::Result<void> submit(const aa::ipc::VideoAccessUnit&) override {
        return {};
    }
    [[nodiscard]] aa::core::Result<void> end_of_stream() override { return {}; }
    [[nodiscard]] aa::core::Result<std::size_t> pump(Milliseconds) override {
        return std::size_t{0};
    }
    [[nodiscard]] const aa::consumer::DecodeReport& report() const noexcept override {
        return report_;
    }
    void close() noexcept override { report_.frames_lost_close += stranded_; stranded_ = 0; }

private:
    aa::consumer::DecodeReport& report_;
    std::uint64_t stranded_;
};

TEST(DummyDisplayContractRender, DecodeLossReportsDiscardsAndCloseStrandedAus) {
    using Clock = DecodeLossTelemetry::Clock;
    const Clock::time_point t0{std::chrono::seconds{100}};
    DecodeLossTelemetry loss;
    aa::consumer::DecodeReport report;
    report.frames_discarded_awaiting_idr = 4;
    report.awaiting_idr = true;
    auto lines = loss.observe(report, t0);
    ASSERT_EQ(lines.size(), 1U);
    EXPECT_EQ(lines[0], "{\"event\":\"decode_loss\",\"reason\":\"discarded_awaiting_idr\","
                        "\"count\":4,\"awaiting_idr\":true}");
    // Rate-limited like every reason, never lost: coalesced into the flush.
    report.frames_discarded_awaiting_idr = 9;
    EXPECT_TRUE(loss.observe(report, t0 + std::chrono::milliseconds{10}).empty());

    std::vector<std::string> emitted;
    {
        LossReportingDecodeSession session(
            std::make_unique<ClosingReportSession>(report, 3), loss,
            [&emitted](std::string line) { emitted.push_back(std::move(line)); });
        session.close();
    }
    EXPECT_EQ(emitted, (std::vector<std::string>{
        "{\"event\":\"decode_loss\",\"reason\":\"session_closed\",\"count\":3,"
        "\"awaiting_idr\":true}",
        "{\"event\":\"decode_loss\",\"reason\":\"discarded_awaiting_idr\",\"count\":9,"
        "\"awaiting_idr\":true}"}));
}

TEST(DummyDisplayBackpressure, RetryableRejectionIsResubmittedExactlyOnce) {
    BackpressureFixture fixture;
    fixture.decoder.queue_full_rejections = 1;
    ASSERT_TRUE(fixture.attach("BackpressureRetry"));
    const std::vector<aa::ipc::VideoAccessUnit> units{
        {7, 70, kTimestampBaseNs, true, {0x00, 0x00, 0x01, 0x65, 0x11}}};
    ASSERT_TRUE(fixture.start(units));
    ASSERT_TRUE(fixture.finish_feeding());

    // The first submission is byte-rejected, but the controller still pumps
    // the decoder so its deterministic backlog drain can make space.
    auto pumped = fixture.controller->pump(Milliseconds{0});
    ASSERT_TRUE(pumped.has_value());
    EXPECT_EQ(pumped.value(), 0U);
    EXPECT_EQ(fixture.decoder.pumps, 1U);
    ASSERT_EQ(fixture.decoder.submissions.size(), 1U);
    EXPECT_TRUE(fixture.decoder.accepted.empty());
    const auto rejected = fixture.decoder.submissions.front();

    // The next pump retries the complete AU before observing the closed input.
    pumped = fixture.controller->pump(Milliseconds{0});
    ASSERT_TRUE(pumped.has_value());
    ASSERT_EQ(fixture.decoder.submissions.size(), 2U);
    EXPECT_EQ(fixture.decoder.submissions[1], rejected);
    ASSERT_EQ(fixture.decoder.accepted.size(), 1U);
    EXPECT_EQ(fixture.decoder.accepted.front(), rejected);
    EXPECT_EQ(fixture.decoder.eofs, 1U);

    // EOS and further pumping never duplicate the accepted unit.
    ASSERT_TRUE(fixture.controller->pump(Milliseconds{0}).has_value());
    EXPECT_EQ(fixture.decoder.submissions.size(), 2U);
    EXPECT_EQ(fixture.decoder.accepted.size(), 1U);
    EXPECT_EQ(fixture.decoder.eofs, 1U);
    ASSERT_TRUE(fixture.controller->stop_projection().has_value());
    EXPECT_EQ(fixture.decoder.closes, 1U);
    EXPECT_TRUE(fixture.feeder_ok.load());
}

TEST(DummyDisplayBackpressure, PendingUnitAppliesSourceBackpressureAndPreservesOrder) {
    BackpressureFixture fixture;
    fixture.decoder.queue_full_rejections = 2;
    ASSERT_TRUE(fixture.attach("BackpressureOrder"));
    const std::vector<aa::ipc::VideoAccessUnit> units{
        {11, 110, kTimestampBaseNs, true, {0x00, 0x00, 0x01, 0x65, 0x21}},
        {12, 111, kTimestampBaseNs + kFramePeriodNs, false,
         {0x00, 0x00, 0x01, 0x41, 0x22}},
        {13, 112, kTimestampBaseNs + 2 * kFramePeriodNs, false,
         {0x00, 0x00, 0x01, 0x41, 0x23}}};
    ASSERT_TRUE(fixture.start(units));
    ASSERT_TRUE(fixture.finish_feeding());

    // Capacity is exactly one pending AU. While it remains rejected, later
    // units stay in the video socket: no receive-past, overwrite or queue
    // growth is possible, and source backpressure is the saturation policy.
    for (std::size_t attempt = 0; attempt < 2; ++attempt) {
        auto pumped = fixture.controller->pump(Milliseconds{0});
        ASSERT_TRUE(pumped.has_value());
        ASSERT_EQ(fixture.decoder.submissions.size(), attempt + 1);
        EXPECT_TRUE(fixture.decoder.accepted.empty());
        for (const auto& submission : fixture.decoder.submissions) {
            EXPECT_EQ(submission, fixture.decoder.submissions.front());
        }
    }
    ASSERT_EQ(fixture.decoder.submissions.size(), 2U);
    const auto rejected = fixture.decoder.submissions.front();

    auto pumped = fixture.controller->pump(Milliseconds{0});
    ASSERT_TRUE(pumped.has_value());
    ASSERT_EQ(fixture.decoder.submissions.size(), 5U);
    ASSERT_EQ(fixture.decoder.accepted.size(), units.size());
    EXPECT_EQ(fixture.decoder.accepted.front(), rejected);
    for (std::size_t index = 0; index < units.size(); ++index) {
        const auto& accepted = fixture.decoder.accepted[index];
        EXPECT_EQ(accepted, fixture.decoder.submissions[index + 2]);
        EXPECT_EQ(accepted.frame, units[index].frame);
        EXPECT_EQ(accepted.timestamp_ns, units[index].timestamp_ns);
        EXPECT_EQ(accepted.payload, units[index].payload);
    }
    EXPECT_EQ(fixture.decoder.eofs, 1U);
    ASSERT_TRUE(fixture.controller->stop_projection().has_value());
    EXPECT_EQ(fixture.decoder.closes, 1U);
    EXPECT_TRUE(fixture.feeder_ok.load());
}

TEST(DummyDisplayBackpressure, NonRetryableRejectionsAreNotRetried) {
    for (const auto code : {ErrorCode::ipc_consumer_rejected, ErrorCode::channel_decode_failed}) {
        SCOPED_TRACE(static_cast<std::uint16_t>(code));
        BackpressureFixture fixture;
        fixture.decoder.next_rejection = code;
        ASSERT_TRUE(fixture.attach("BackpressureTerminal" +
                                   std::to_string(static_cast<std::uint16_t>(code))));
        const std::vector<aa::ipc::VideoAccessUnit> units{
            {21, 210, kTimestampBaseNs, true, {0x00, 0x00, 0x01, 0x65, 0x31}}};
        ASSERT_TRUE(fixture.start(units));
        ASSERT_TRUE(fixture.finish_feeding());

        // Waiting-for-IDR discard and terminal decode failure both retain
        // their existing error semantics; neither becomes a pending retry.
        const auto rejected = fixture.controller->pump(Milliseconds{0});
        ASSERT_FALSE(rejected.has_value());
        EXPECT_EQ(rejected.error().code(), code);
        EXPECT_EQ(fixture.decoder.submissions.size(), 1U);
        EXPECT_EQ(fixture.decoder.pumps, 0U);
        EXPECT_TRUE(fixture.decoder.accepted.empty());

        ASSERT_TRUE(fixture.controller->pump(Milliseconds{0}).has_value());
        EXPECT_EQ(fixture.decoder.submissions.size(), 1U);
        EXPECT_EQ(fixture.decoder.eofs, 1U);
        ASSERT_TRUE(fixture.controller->stop_projection().has_value());
        EXPECT_EQ(fixture.decoder.closes, 1U);
        EXPECT_TRUE(fixture.feeder_ok.load());
    }
}

TEST(DummyDisplayBackpressure, StopAndShutdownReleasePendingUnit) {
    for (const bool shutdown : {false, true}) {
        SCOPED_TRACE(shutdown);
        BackpressureFixture fixture;
        fixture.decoder.queue_full_rejections = 1;
        ASSERT_TRUE(fixture.attach(shutdown ? "PendingShutdown" : "PendingStop"));
        const std::vector<aa::ipc::VideoAccessUnit> units{
            {31, 310, kTimestampBaseNs, true, {0x00, 0x00, 0x01, 0x65, 0x41}}};
        ASSERT_TRUE(fixture.start(units));
        ASSERT_TRUE(fixture.finish_feeding());
        ASSERT_TRUE(fixture.controller->pump(Milliseconds{0}).has_value());
        ASSERT_EQ(fixture.decoder.submissions.size(), 1U);
        ASSERT_TRUE(fixture.decoder.accepted.empty());
        ASSERT_EQ(fixture.decoder.live_sessions, 1U);

        // The decoder can now accept, but teardown must discard the pending AU.
        if (shutdown) {
            fixture.controller->shutdown();
            EXPECT_EQ(fixture.controller->state(), DisplayState::unavailable);
            EXPECT_EQ(fixture.controller->consumer(), aa::core::ConsumerId{});
        } else {
            ASSERT_TRUE(fixture.controller->stop_projection().has_value());
            EXPECT_EQ(fixture.controller->state(), DisplayState::idle);
        }
        EXPECT_EQ(fixture.decoder.closes, 1U);
        EXPECT_EQ(fixture.decoder.live_sessions, 0U);
        const auto after_stop = fixture.controller->pump(Milliseconds{0});
        ASSERT_FALSE(after_stop.has_value());
        EXPECT_EQ(after_stop.error().code(), ErrorCode::session_illegal_transition);
        EXPECT_EQ(fixture.decoder.submissions.size(), 1U);
        EXPECT_EQ(fixture.decoder.eofs, 0U);
        EXPECT_TRUE(fixture.decoder.accepted.empty());

        if (!shutdown) {
            // A fresh projection must not inherit or replay the discarded AU.
            auto fresh = units;
            fresh.front().frame = 32;
            fresh.front().payload.back() = 0x42;
            ASSERT_TRUE(fixture.start(fresh));
            ASSERT_TRUE(fixture.finish_feeding());
            ASSERT_TRUE(fixture.controller->pump(Milliseconds{0}).has_value());
            ASSERT_EQ(fixture.decoder.accepted.size(), 1U);
            EXPECT_EQ(fixture.decoder.accepted.front().frame, 32U);
            EXPECT_EQ(fixture.decoder.accepted.front().payload, fresh.front().payload);
            EXPECT_EQ(fixture.decoder.submissions.size(), 2U);
        }
        fixture.controller->shutdown();
        fixture.controller->shutdown();
        EXPECT_EQ(fixture.decoder.live_sessions, 0U);
        EXPECT_EQ(fixture.decoder.closes, shutdown ? 1U : 2U);
        EXPECT_EQ(fixture.controller->state(), DisplayState::unavailable);
        EXPECT_EQ(fixture.controller->consumer(), aa::core::ConsumerId{});
    }
}

TEST(DummyDisplayBackpressure, RetryBecomesNonRetryableAndReleasesPendingUnit) {
    for (const auto code : {ErrorCode::ipc_consumer_rejected, ErrorCode::channel_decode_failed}) {
        SCOPED_TRACE(static_cast<std::uint16_t>(code));
        BackpressureFixture fixture;
        fixture.decoder.queue_full_rejections = 1;
        ASSERT_TRUE(
            fixture.attach("PendingTerminal" + std::to_string(static_cast<std::uint16_t>(code))));
        const std::vector<aa::ipc::VideoAccessUnit> units{
            {41, 410, kTimestampBaseNs, true, {0x00, 0x00, 0x01, 0x65, 0x51}},
            {42, 411, kTimestampBaseNs + kFramePeriodNs, true, {0x00, 0x00, 0x01, 0x65, 0x52}}};
        ASSERT_TRUE(fixture.start(units));
        ASSERT_TRUE(fixture.finish_feeding());
        ASSERT_TRUE(fixture.controller->pump(Milliseconds{0}).has_value());
        ASSERT_EQ(fixture.decoder.submissions.size(), 1U);
        fixture.decoder.next_rejection = code;

        const auto failed = fixture.controller->pump(Milliseconds{0});
        ASSERT_FALSE(failed.has_value());
        EXPECT_EQ(failed.error().code(), code);
        ASSERT_EQ(fixture.decoder.submissions.size(), 2U);
        EXPECT_EQ(fixture.decoder.submissions[0], fixture.decoder.submissions[1]);
        EXPECT_TRUE(fixture.decoder.accepted.empty());
        EXPECT_EQ(fixture.decoder.pumps, 1U);

        ASSERT_TRUE(fixture.controller->pump(Milliseconds{0}).has_value());
        ASSERT_EQ(fixture.decoder.accepted.size(), 1U);
        EXPECT_EQ(fixture.decoder.accepted.front().frame, 42U);
        EXPECT_EQ(fixture.decoder.submissions.size(), 3U);
        EXPECT_EQ(fixture.decoder.eofs, 1U);
        ASSERT_TRUE(fixture.controller->pump(Milliseconds{0}).has_value());
        EXPECT_EQ(fixture.decoder.submissions.size(), 3U);
        ASSERT_TRUE(fixture.controller->stop_projection().has_value());
        EXPECT_EQ(fixture.decoder.live_sessions, 0U);
    }
}

TEST(DummyDisplayBackpressure, SaturationDropsUpstreamThenRecoversOnNextIdr) {
    using aa::ipc::SendStatus;
    BackpressureFixture fixture;
    fixture.decoder.queue_full_rejections = 2;
    aa::ipc::NegotiatedLimits limits{};
    limits.socket_budget_bytes = 16384;
    ASSERT_TRUE(fixture.attach("PendingProducerDrops", limits));
    const std::vector<aa::ipc::VideoAccessUnit> units{
        {1, 0, kTimestampBaseNs, true, {0x00, 0x00, 0x01, 0x65, 0x61}}};
    ASSERT_TRUE(fixture.start(units, true));
    ASSERT_TRUE(fixture.finish_feeding());
    ASSERT_TRUE(fixture.live_producer.has_value());
    auto& producer = fixture.live_producer.value();
    ASSERT_TRUE(fixture.controller->pump(Milliseconds{0}).has_value());
    ASSERT_EQ(fixture.decoder.submissions.size(), 1U);
    ASSERT_TRUE(fixture.decoder.accepted.empty());

    // One datagram per AU avoids partial-fragment ambiguity. No consumer
    // reads occur while the controller owns its single rejected AU.
    const std::vector<std::uint8_t> payload(1024, 0x7a);
    std::uint64_t frame = 2;
    std::size_t sent = 0;
    bool dropped = false;
    for (; frame < 1024; ++frame) {
        const auto result = producer.send_access_unit({frame, frame, false, payload});
        ASSERT_TRUE(result.has_value());
        if (result.value() == SendStatus::dropped_backpressure) {
            dropped = true;
            break;
        }
        ASSERT_EQ(result.value(), SendStatus::sent);
        ++sent;
    }
    ASSERT_TRUE(dropped);
    EXPECT_GT(sent, 0U);
    EXPECT_EQ(producer.backpressure_events(), 1U);
    EXPECT_EQ(producer.dropped(), 1U);
    ASSERT_TRUE(fixture.controller->pump(Milliseconds{0}).has_value());
    ASSERT_EQ(fixture.decoder.submissions.size(), 2U);
    EXPECT_EQ(fixture.decoder.submissions[0], fixture.decoder.submissions[1]);
    EXPECT_TRUE(fixture.decoder.accepted.empty());

    // The retained AU and all fully queued AUs drain exactly once in order.
    for (std::size_t attempt = 0; attempt < sent + 2 && fixture.decoder.accepted.size() < sent + 1;
         ++attempt) {
        ASSERT_TRUE(fixture.controller->pump(Milliseconds{0}).has_value());
    }
    ASSERT_EQ(fixture.decoder.accepted.size(), sent + 1);
    for (std::size_t index = 0; index < sent + 1; ++index) {
        EXPECT_EQ(fixture.decoder.accepted[index].frame, index + 1);
    }
    const auto suppressed = producer.send_access_unit({++frame, frame, false, payload});
    ASSERT_TRUE(suppressed.has_value());
    EXPECT_EQ(suppressed.value(), SendStatus::dropped_waiting_idr);
    EXPECT_EQ(producer.dropped(), 2U);
    ASSERT_TRUE(fixture.controller->pump(Milliseconds{0}).has_value());
    EXPECT_EQ(fixture.decoder.accepted.size(), sent + 1);

    const auto idr_frame = ++frame;
    const auto recovered = producer.send_access_unit({idr_frame, idr_frame, true, payload});
    ASSERT_TRUE(recovered.has_value());
    ASSERT_EQ(recovered.value(), SendStatus::sent);
    ASSERT_TRUE(fixture.controller->pump(Milliseconds{0}).has_value());
    ASSERT_EQ(fixture.decoder.accepted.size(), sent + 2);
    EXPECT_EQ(fixture.decoder.accepted.back().frame, idr_frame);
    EXPECT_TRUE(fixture.decoder.accepted.back().idr);
    EXPECT_EQ(fixture.decoder.accepted.back().payload, payload);

    const auto resumed = producer.send_access_unit({++frame, frame, false, payload});
    ASSERT_TRUE(resumed.has_value());
    ASSERT_EQ(resumed.value(), SendStatus::sent);
    producer.close();
    ASSERT_TRUE(fixture.controller->pump(Milliseconds{0}).has_value());
    ASSERT_EQ(fixture.decoder.accepted.size(), sent + 3);
    EXPECT_EQ(fixture.decoder.accepted.back().frame, frame);
    EXPECT_FALSE(fixture.decoder.accepted.back().idr);
    EXPECT_EQ(fixture.decoder.eofs, 1U);
    ASSERT_TRUE(fixture.controller->stop_projection().has_value());
    EXPECT_EQ(fixture.decoder.live_sessions, 0U);
}

TEST(DummyDisplayStopRecovery, RejectedStopRetainsMediaThenRetryRecovers) {
    // (a) the receiver rejects StopProjection and still reports projecting:
    // the ORIGINAL error is returned, the media is retained in stop_failed,
    // a new start is rejected before any remote StartProjection, and a
    // successful retry closes the media exactly once and lands idle.
    ScriptedReceiver::Script script{};
    script["StopProjection"] = {ScriptedReply{.kind = ScriptedReply::Kind::error},
                                ScriptedReply{.kind = ScriptedReply::Kind::ok}};
    script["GetState"] = {ScriptedReply{.kind = ScriptedReply::Kind::ok, .consumer = 1,
                                        .projecting = true}};
    auto fixture = StopFixture::bring_up(script, "StopRejected");
    ASSERT_NE(fixture, nullptr);
    ASSERT_EQ(fixture->display().state(), DisplayState::idle);
    ASSERT_TRUE(fixture->display().start_projection(fixture->socket()).has_value());
    ASSERT_EQ(fixture->display().state(), DisplayState::projecting);

    // When: the stop is rejected and the snapshot still reports projecting.
    const auto failed = fixture->display().stop_projection();

    // Then: the original typed error is reported and inactivity stays
    // unconfirmed - media retained, start prohibited, stop retry allowed.
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(failed.error().code(), ErrorCode::session_illegal_transition);
    EXPECT_EQ(fixture->display().state(), DisplayState::stop_failed);
    EXPECT_EQ(fixture->closes, 0);
    EXPECT_TRUE(fixture->display().helper_started());
    ASSERT_TRUE(fixture->display().pump(Milliseconds{0}).has_value());

    // When: a new start is requested while unconfirmed.
    const auto denied = fixture->display().start_projection(fixture->socket());

    // Then: it is rejected locally, BEFORE any remote StartProjection.
    ASSERT_FALSE(denied.has_value());
    EXPECT_EQ(denied.error().code(), ErrorCode::session_illegal_transition);
    EXPECT_EQ(fixture->receiver->count_calls("StartProjection"), 1U);

    // When: the stop retry succeeds.
    const auto recovered = fixture->display().stop_projection();

    // Then: media closes exactly once and the state recovers to idle.
    ASSERT_TRUE(recovered.has_value());
    EXPECT_EQ(fixture->display().state(), DisplayState::idle);
    EXPECT_EQ(fixture->closes, 1);
    EXPECT_EQ(fixture->receiver->count_calls("StopProjection"), 2U);
}

TEST(DummyDisplayStopRecovery, NeverReplyingStopTimesOutThenRetryRecovers) {
    // (b) the receiver never replies to StopProjection: the client sees the
    // REAL BusIo read timeout (transport_io), the same stop_failed shape as
    // (a) results, and the retry recovers.
    ScriptedReceiver::Script script{};
    script["StopProjection"] = {ScriptedReply{.kind = ScriptedReply::Kind::withhold},
                                ScriptedReply{.kind = ScriptedReply::Kind::ok}};
    script["GetState"] = {ScriptedReply{.kind = ScriptedReply::Kind::ok, .consumer = 1,
                                        .projecting = true}};
    auto fixture = StopFixture::bring_up(script, "StopTimeout");
    ASSERT_NE(fixture, nullptr);
    ASSERT_TRUE(fixture->display().start_projection(fixture->socket()).has_value());

    // When: the stop is never answered.
    const auto failed = fixture->display().stop_projection();

    // Then: the read timeout is the reported original error and the state is
    // stop_failed with the media retained.
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(failed.error().code(), ErrorCode::transport_io);
    EXPECT_EQ(fixture->display().state(), DisplayState::stop_failed);
    EXPECT_EQ(fixture->closes, 0);
    ASSERT_FALSE(fixture->display().start_projection(fixture->socket()).has_value());
    EXPECT_EQ(fixture->receiver->count_calls("StartProjection"), 1U);

    // When: the retry is answered.
    const auto recovered = fixture->display().stop_projection();

    // Then: media closes exactly once and idle returns.
    ASSERT_TRUE(recovered.has_value());
    EXPECT_EQ(fixture->display().state(), DisplayState::idle);
    EXPECT_EQ(fixture->closes, 1);
}

TEST(DummyDisplayStopRecovery, WithheldReplyButStoppedSnapshotRecoversToIdle) {
    // (c) the stop EXECUTED but its reply was withheld: the snapshot confirms
    // stopped, so the media is closed exactly once and the state recovers to
    // idle - while the ORIGINAL transport_io is still returned (the failure
    // is reported even when reality recovered).
    ScriptedReceiver::Script script{};
    script["StopProjection"] = {ScriptedReply{.kind = ScriptedReply::Kind::withhold}};
    script["GetState"] = {ScriptedReply{.kind = ScriptedReply::Kind::ok, .consumer = 1,
                                        .projecting = false}};
    auto fixture = StopFixture::bring_up(script, "StopWithheld");
    ASSERT_NE(fixture, nullptr);
    ASSERT_TRUE(fixture->display().start_projection(fixture->socket()).has_value());

    // When: the stop executes but its reply never arrives.
    const auto failed = fixture->display().stop_projection();

    // Then: the original error is returned, the media is released once and
    // the confirmed reality (stopped) is the shown state.
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(failed.error().code(), ErrorCode::transport_io);
    EXPECT_EQ(fixture->display().state(), DisplayState::idle);
    EXPECT_EQ(fixture->closes, 1);
    EXPECT_EQ(fixture->display().consumer(), aa::core::ConsumerId{1});
}

TEST(DummyDisplayStopRecovery, StopAndReconciliationBothFailRetainStopFailed) {
    // (d) the stop fails AND the GetState reconciliation fails: inactivity
    // stays unconfirmed - media retained, stop_failed.
    ScriptedReceiver::Script script{};
    script["StopProjection"] = {ScriptedReply{.kind = ScriptedReply::Kind::error}};
    script["GetState"] = {ScriptedReply{.kind = ScriptedReply::Kind::error,
                                        .error_name =
                                            "org.custom.AndroidAutoReceiver1.Error.PeerUnauthorized"}};
    auto fixture = StopFixture::bring_up(script, "StopBothFail");
    ASSERT_NE(fixture, nullptr);
    ASSERT_TRUE(fixture->display().start_projection(fixture->socket()).has_value());

    // When: both the stop and the reconciliation are rejected.
    const auto failed = fixture->display().stop_projection();

    // Then: the original stop error is returned and the unconfirmed state
    // retains the media.
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(failed.error().code(), ErrorCode::session_illegal_transition);
    EXPECT_EQ(fixture->display().state(), DisplayState::stop_failed);
    EXPECT_EQ(fixture->closes, 0);
}

TEST(DummyDisplayStopRecovery, LostRegistrationReconcilesToUnavailableAndClearsId) {
    // (e) the reconciliation snapshot no longer names this consumer (zero or
    // foreign id): the media is released, the consumer id cleared and the
    // shown state becomes unavailable.
    for (const std::uint64_t snapshot_consumer : {0ULL, 999ULL}) {
        ScriptedReceiver::Script script{};
        script["StopProjection"] = {ScriptedReply{.kind = ScriptedReply::Kind::error}};
        script["GetState"] = {ScriptedReply{.kind = ScriptedReply::Kind::ok,
                                            .consumer = snapshot_consumer, .projecting = true}};
        auto fixture = StopFixture::bring_up(script, "StopLost" + std::to_string(snapshot_consumer));
        ASSERT_NE(fixture, nullptr);
        ASSERT_TRUE(fixture->display().start_projection(fixture->socket()).has_value());

        // When: the snapshot reports a different/zero consumer.
        const auto failed = fixture->display().stop_projection();

        // Then: lost registration wins - unavailable, cleared id, media
        // released exactly once, the ORIGINAL stop error still reported.
        ASSERT_FALSE(failed.has_value());
        EXPECT_EQ(failed.error().code(), ErrorCode::session_illegal_transition);
        EXPECT_EQ(fixture->display().state(), DisplayState::unavailable);
        EXPECT_EQ(fixture->display().consumer(), aa::core::ConsumerId{});
        EXPECT_FALSE(fixture->display().helper_started());
        EXPECT_EQ(fixture->closes, 1);
    }
}

TEST(DummyDisplayStopRecovery, StartupRollbackFailureIsNotIdleUnlessStoppedConfirmed) {
    // (f) startup media failure (decode factory) plus a FAILED rollback stop
    // whose snapshot still reports projecting: the ORIGINAL startup error is
    // returned and the state is stop_failed - never a false idle.
    ScriptedReceiver::Script script{};
    script["StopProjection"] = {ScriptedReply{.kind = ScriptedReply::Kind::error}};
    script["GetState"] = {ScriptedReply{.kind = ScriptedReply::Kind::ok, .consumer = 1,
                                        .projecting = true}};
    auto fixture = StopFixture::bring_up(script, "StopStartupFail", true);
    ASSERT_NE(fixture, nullptr);

    // When: projection start fails at the decode factory and the rollback
    // stop is rejected.
    const auto started = fixture->display().start_projection(fixture->socket());

    // Then: the original startup error is preserved and the state is NOT
    // idle (inactivity unconfirmed), with no session ever started.
    ASSERT_FALSE(started.has_value());
    EXPECT_EQ(started.error().code(), ErrorCode::channel_decode_unavailable);
    EXPECT_EQ(fixture->display().state(), DisplayState::stop_failed);
    EXPECT_FALSE(fixture->display().helper_started());
    EXPECT_EQ(fixture->opens, 1);
    EXPECT_EQ(fixture->closes, 0);
}

TEST(DummyDisplayStopRecovery, StartupRollbackWithStoppedSnapshotLandsIdle) {
    // (f, confirmed variant) the rollback stop is rejected but the snapshot
    // confirms stopped: the ORIGINAL startup error is still returned while
    // the state is allowed to land idle (stopped was confirmed).
    ScriptedReceiver::Script script{};
    script["StopProjection"] = {ScriptedReply{.kind = ScriptedReply::Kind::error}};
    script["GetState"] = {ScriptedReply{.kind = ScriptedReply::Kind::ok, .consumer = 1,
                                        .projecting = false}};
    auto fixture = StopFixture::bring_up(script, "StopStartupStop", true);
    ASSERT_NE(fixture, nullptr);

    // When: projection start fails and the rollback stop is rejected while
    // the snapshot reports stopped.
    const auto started = fixture->display().start_projection(fixture->socket());

    // Then: the original error is preserved and the confirmed reality (idle)
    // is the shown state.
    ASSERT_FALSE(started.has_value());
    EXPECT_EQ(started.error().code(), ErrorCode::channel_decode_unavailable);
    EXPECT_EQ(fixture->display().state(), DisplayState::idle);
    EXPECT_FALSE(fixture->display().helper_started());
}

namespace {

class OwnedRuntime final {
public:
    OwnedRuntime() : path_(private_runtime_dir()) {}
    ~OwnedRuntime() {
        if (!path_.empty()) {
            std::error_code error;
            std::filesystem::remove_all(path_, error);
            EXPECT_FALSE(error) << error.message();
        }
    }
    const std::string& path() const { return path_; }
    OwnedRuntime(const OwnedRuntime&) = delete;
    OwnedRuntime& operator=(const OwnedRuntime&) = delete;
private:
    std::string path_;
};

class FactoryLatch final {
public:
    bool hold() {
        std::unique_lock lock(mutex_);
        entered_ = true;
        condition_.notify_all();
        return condition_.wait_for(lock, std::chrono::seconds{5}, [this] { return released_; });
    }
    bool await_entered() {
        std::unique_lock lock(mutex_);
        return condition_.wait_for(lock, std::chrono::seconds{2}, [this] { return entered_; });
    }
    void release() {
        const std::lock_guard lock(mutex_);
        released_ = true;
        condition_.notify_all();
    }
private:
    std::mutex mutex_;
    std::condition_variable condition_;
    bool entered_{false};
    bool released_{false};
};

class StartupGuard final {
public:
    StartupGuard(FactoryLatch& latch, std::thread& worker) : latch_(latch), worker_(worker) {}
    ~StartupGuard() {
        latch_.release();
        if (worker_.joinable()) {
            worker_.join();
        }
    }
private:
    FactoryLatch& latch_;
    std::thread& worker_;
};

void exercise_factory_barrier(bool fail_while_held) {
    // Given: a registered display consumer and a live video server
    ScriptedReceiver::Script script{};
    script["StartProjection"] = {ScriptedReply{.kind = ScriptedReply::Kind::ok}};
    script["StopProjection"] = {ScriptedReply{.kind = ScriptedReply::Kind::ok}};
    auto receiver = ScriptedReceiver::start(script);
    ASSERT_NE(receiver, nullptr);

    auto client = ControlBusClient::connect();
    ASSERT_TRUE(client.has_value());

    OwnedRuntime runtime;
    ASSERT_FALSE(runtime.path().empty());
    const auto socket = aa::ipc::video_socket_path_in(runtime.path());
    auto server = aa::ipc::VideoServer::listen(socket, aa::ipc::VideoServerOptions{{}, aa::ipc::current_uid()});
    ASSERT_TRUE(server.has_value());

    FactoryLatch latch;
    int opens = 0;
    int closes = 0;
    int submits = 0;
    int eofs = 0;

    auto barrier_factory = [&](const aa::consumer::DecodeConfig&) -> aa::core::Result<std::unique_ptr<DecodeSession>> {
        ++opens;
        if (!latch.hold() || fail_while_held) {
            return aa::Error{ErrorCode::timeout};
        }
        return std::unique_ptr<DecodeSession>(std::make_unique<RecordingSession>(&opens, &closes, &submits, &eofs));
    };

    RecordingFrameTarget frames;
    auto controller = DisplayController::attach(
        DisplayController::Deps{client.value(), barrier_factory, frames},
        test_config("StartupBarrier"));
    ASSERT_TRUE(controller.has_value());

    // When: starting projection asynchronously with decode factory held on barrier
    std::optional<aa::core::Result<void>> starter_result;
    std::thread starter([&] { starter_result.emplace(controller.value().start_projection(socket)); });
    StartupGuard guard(latch, starter);
    ASSERT_TRUE(latch.await_entered());
    if (fail_while_held) {
        FAIL() << "injected held-factory assertion";
    }

    // Then: remote StartProjection was invoked but no video connection was accepted yet
    EXPECT_EQ(receiver->count_calls("StartProjection"), 1U);
    ::pollfd descriptor{server.value().native_handle(), POLLIN, 0};
    EXPECT_EQ(::poll(&descriptor, 1, 150), 0);
    latch.release();
    auto accepted = server.value().accept_consumer(Milliseconds{2000});
    ASSERT_TRUE(accepted.has_value());
    starter.join();
    ASSERT_TRUE(starter_result.has_value());
    ASSERT_TRUE(starter_result->has_value());
    EXPECT_EQ(controller.value().state(), DisplayState::projecting);
    EXPECT_EQ(opens, 1);
}

} // namespace

TEST(DummyDisplayStartupReadiness, FactoryRunsBeforeVideoConnectionWithBarrier) {
    exercise_factory_barrier(false);
}

TEST(DummyDisplayStartupReadiness, FatalAssertionReleasesHeldFactoryBeforeJoining) {
    const auto before = std::chrono::steady_clock::now();
    EXPECT_FATAL_FAILURE(exercise_factory_barrier(true), "injected held-factory assertion");
    EXPECT_LT(std::chrono::steady_clock::now() - before, std::chrono::seconds{2});
}

TEST(DummyDisplayStartupReadiness, DecoderFailureRejectsBeforeAnyAcceptedVideoConsumer) {
    // Given: a registered display consumer and a failing decode factory
    ScriptedReceiver::Script script{};
    script["StartProjection"] = {ScriptedReply{.kind = ScriptedReply::Kind::ok}};
    script["StopProjection"] = {ScriptedReply{.kind = ScriptedReply::Kind::ok}};
    auto receiver = ScriptedReceiver::start(script);
    ASSERT_NE(receiver, nullptr);

    auto client = ControlBusClient::connect();
    ASSERT_TRUE(client.has_value());

    OwnedRuntime runtime;
    ASSERT_FALSE(runtime.path().empty());
    const auto socket = aa::ipc::video_socket_path_in(runtime.path());
    auto server = aa::ipc::VideoServer::listen(socket, aa::ipc::VideoServerOptions{{}, aa::ipc::current_uid()});
    ASSERT_TRUE(server.has_value());

    int opens = 0;
    auto failing_factory = [&](const aa::consumer::DecodeConfig&) -> aa::core::Result<std::unique_ptr<DecodeSession>> {
        ++opens;
        return aa::Error{ErrorCode::channel_decode_unavailable};
    };

    RecordingFrameTarget frames;
    auto controller = DisplayController::attach(
        DisplayController::Deps{client.value(), failing_factory, frames},
        test_config("StartupFailNoAccept"));
    ASSERT_TRUE(controller.has_value());

    // When: projection start is attempted
    const auto started = controller.value().start_projection(socket);

    // Then: start fails with decode error, rolls back remote projection, and never connects video
    ASSERT_FALSE(started.has_value());
    EXPECT_EQ(started.error().code(), ErrorCode::channel_decode_unavailable);
    EXPECT_EQ(controller.value().state(), DisplayState::idle);
    EXPECT_EQ(receiver->count_calls("StartProjection"), 1U);
    EXPECT_EQ(receiver->count_calls("StopProjection"), 1U);

    EXPECT_EQ(opens, 1);
    EXPECT_FALSE(controller.value().helper_started());
    ::pollfd descriptor{server.value().native_handle(), POLLIN, 0};
    EXPECT_EQ(::poll(&descriptor, 1, 150), 0);
}

TEST(DummyDisplayStartupReadiness, WaitsForAVideoSocketThatOpensAfterTheStartReply) {
    // Given: a receiver that answers StartProjection before it listens
    OwnedRuntime runtime;
    ASSERT_FALSE(runtime.path().empty());
    const auto socket = aa::ipc::video_socket_path_in(runtime.path());
    ScriptedReceiver::Script script{};
    script["StartProjection"] = {ScriptedReply{.kind = ScriptedReply::Kind::ok}};
    script["StopProjection"] = {ScriptedReply{.kind = ScriptedReply::Kind::ok}};
    auto receiver = ScriptedReceiver::start(script);
    ASSERT_NE(receiver, nullptr);
    auto client = ControlBusClient::connect();
    ASSERT_TRUE(client.has_value());
    int opens = 0, closes = 0, submits = 0, eofs = 0;
    auto factory = [&](const aa::consumer::DecodeConfig&) -> aa::core::Result<std::unique_ptr<DecodeSession>> {
        ++opens;
        return std::unique_ptr<DecodeSession>(std::make_unique<RecordingSession>(&opens, &closes, &submits, &eofs));
    };
    RecordingFrameTarget frames;
    auto config = test_config("LateVideoSocket");
    config.video_connect_budget = aa::core::Milliseconds{5000};
    auto controller = DisplayController::attach(
        DisplayController::Deps{client.value(), factory, frames}, config);
    ASSERT_TRUE(controller.has_value());

    // When: the socket appears 200 ms after the start request
    bool accepted = false;
    std::jthread late([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds{200});
        auto server = aa::ipc::VideoServer::listen(socket, aa::ipc::VideoServerOptions{{}, aa::ipc::current_uid()});
        if (server) accepted = server.value().accept_consumer(aa::core::Milliseconds{5000}).has_value();
    });
    const auto started = controller.value().start_projection(socket);
    late.join();

    // Then: the same start succeeds, without a stop that would end the phone session
    EXPECT_TRUE(started.has_value());
    EXPECT_TRUE(accepted);
    EXPECT_EQ(controller.value().state(), DisplayState::projecting);
    EXPECT_EQ(receiver->count_calls("StopProjection"), 0U);
}

TEST(DummyDisplayStartupReadiness, ConnectFailureClosesHelperExactlyOnceAndRollsBack) {
    // Given: successful decode factory but unreachable video socket
    OwnedRuntime runtime;
    ASSERT_FALSE(runtime.path().empty());
    ScriptedReceiver::Script script{};
    script["StartProjection"] = {ScriptedReply{.kind = ScriptedReply::Kind::ok}};
    script["StopProjection"] = {ScriptedReply{.kind = ScriptedReply::Kind::ok}};
    auto receiver = ScriptedReceiver::start(script);
    ASSERT_NE(receiver, nullptr);

    auto client = ControlBusClient::connect();
    ASSERT_TRUE(client.has_value());

    int opens = 0;
    int closes = 0;
    int submits = 0;
    int eofs = 0;
    auto factory = [&](const aa::consumer::DecodeConfig&) -> aa::core::Result<std::unique_ptr<DecodeSession>> {
        ++opens;
        return std::unique_ptr<DecodeSession>(std::make_unique<RecordingSession>(&opens, &closes, &submits, &eofs));
    };

    RecordingFrameTarget frames;
    auto controller = DisplayController::attach(
        DisplayController::Deps{client.value(), factory, frames},
        test_config("ConnectFailCloseHelper"));
    ASSERT_TRUE(controller.has_value());

    const auto non_existent_socket = aa::ipc::video_socket_path_in(runtime.path());

    // When: start projection is called
    const auto started = controller.value().start_projection(non_existent_socket);

    // Then: connect failure is returned, helper is closed once, and projection rolled back
    ASSERT_FALSE(started.has_value());
    EXPECT_EQ(started.error().code(), ErrorCode::transport_unavailable);
    EXPECT_EQ(controller.value().state(), DisplayState::idle);
    EXPECT_EQ(receiver->count_calls("StartProjection"), 1U);
    EXPECT_EQ(receiver->count_calls("StopProjection"), 1U);
    EXPECT_EQ(opens, 1);
    EXPECT_EQ(closes, 1);
    EXPECT_FALSE(controller.value().helper_started());
}

TEST(DummyDisplayContractRender, ARequestedReopenSurvivesAFailedPlanLookup) {
    // Review of #356 P3: a live path switch asks for a reopen at the next IDR.
    // When that IDR cannot get a decode plan the reopen stays owed and runs
    // at the IDR after.
    OwnedRuntime runtime;
    ASSERT_FALSE(runtime.path().empty());
    auto service = ServiceHarness::start();
    ASSERT_NE(service, nullptr);
    auto client = ControlBusClient::connect();
    ASSERT_TRUE(client);
    int opens = 0, closes = 0, submits = 0, eofs = 0;
    auto factory = [&](const aa::consumer::DecodeConfig&)
        -> aa::core::Result<std::unique_ptr<DecodeSession>> {
        ++opens;
        return std::unique_ptr<DecodeSession>(
            std::make_unique<RecordingSession>(&opens, &closes, &submits, &eofs));
    };
    RecordingFrameTarget frames;
    auto controller = DisplayController::attach(
        DisplayController::Deps{client.value(), factory, frames}, test_config("ReopenRetry"));
    ASSERT_TRUE(controller);
    int lookups = 0;
    controller.value().defer_decode_until_video([&]() -> aa::core::Result<void> {
        if (++lookups == 2) return aa::Error{ErrorCode::timeout};
        return {};
    });
    const auto socket = aa::ipc::video_socket_path_in(runtime.path());
    auto server = aa::ipc::VideoServer::listen(socket, {{}, aa::ipc::current_uid()});
    ASSERT_TRUE(server);
    std::optional<aa::ipc::VideoProducer> producer;
    std::thread accept([&] {
        auto accepted = server.value().accept_consumer(Milliseconds{1000});
        if (accepted) producer.emplace(std::move(accepted.value()));
    });
    ThreadGuard guard(accept);
    ASSERT_TRUE(controller.value().start_projection(socket));
    accept.join();
    ASSERT_TRUE(producer);
    const auto units = fixture_units();
    ASSERT_FALSE(units.empty());
    const auto send_idr = [&](std::uint64_t frame) {
        return producer->send_access_unit({frame, kTimestampBaseNs + frame * kFramePeriodNs, true,
                                           units.front().data, kCaps});
    };

    ASSERT_TRUE(send_idr(0));
    ASSERT_TRUE(controller.value().pump(Milliseconds{1000}));
    ASSERT_EQ(opens, 1);

    // The keyframe request may fail on this harness; the reopen is owed anyway.
    static_cast<void>(controller.value().reopen_at_next_idr());
    ASSERT_TRUE(send_idr(1));
    ASSERT_TRUE(controller.value().pump(Milliseconds{1000}));
    EXPECT_EQ(lookups, 2);
    EXPECT_EQ(opens, 1);  // no plan, the running decoder stays

    ASSERT_TRUE(send_idr(2));
    ASSERT_TRUE(controller.value().pump(Milliseconds{1000}));
    EXPECT_EQ(lookups, 3);
    EXPECT_EQ(opens, 2);  // the owed reopen ran
    EXPECT_EQ(closes, 1);

    ASSERT_TRUE(send_idr(3));
    ASSERT_TRUE(controller.value().pump(Milliseconds{1000}));
    EXPECT_EQ(opens, 2);  // and only once
    EXPECT_TRUE(controller.value().stop_projection());
}

TEST(DummyDisplayContractRender, AHandoffWhoseOldTeardownIsUnresolvedIsNotApplied) {
    // Review of #366 round 3: a live switch opens the new decoder, then closes
    // the old one. When that close leaves the teardown unresolved (in the
    // reference display: a refused REQBUFS(0) trips the restart latch), the
    // after_decoder_replaced check fails the reopen instead of applying it.
    OwnedRuntime runtime;
    ASSERT_FALSE(runtime.path().empty());
    auto service = ServiceHarness::start();
    ASSERT_NE(service, nullptr);
    auto client = ControlBusClient::connect();
    ASSERT_TRUE(client);
    int opens = 0, closes = 0, submits = 0, eofs = 0;
    bool latch = false;
    std::vector<std::string> order;
    // The first session stands in for zero copy: its close trips the latch.
    class Unresolved final : public DecodeSession {
    public:
        Unresolved(DecodeSession* inner, bool* latch, std::vector<std::string>* order)
            : inner_(inner), latch_(latch), order_(order) {}
        aa::core::Result<void> submit(const aa::ipc::VideoAccessUnit& unit) override { return inner_->submit(unit); }
        aa::core::Result<void> end_of_stream() override { return inner_->end_of_stream(); }
        aa::core::Result<std::size_t> pump(Milliseconds wait) override { return inner_->pump(wait); }
        const aa::consumer::DecodeReport& report() const noexcept override { return inner_->report(); }
        void close() noexcept override {
            order_->push_back("close_old");
            *latch_ = true;
            inner_->close();
        }
    private:
        DecodeSession* inner_;
        bool* latch_;
        std::vector<std::string>* order_;
    };
    std::vector<std::unique_ptr<DecodeSession>> inners;
    auto factory = [&](const aa::consumer::DecodeConfig&)
        -> aa::core::Result<std::unique_ptr<DecodeSession>> {
        ++opens;
        order.push_back("open");
        inners.push_back(std::make_unique<RecordingSession>(&opens, &closes, &submits, &eofs));
        if (opens == 1) {
            return std::unique_ptr<DecodeSession>(std::make_unique<Unresolved>(inners.back().get(), &latch, &order));
        }
        return std::move(inners.back());
    };
    RecordingFrameTarget frames;
    auto config = test_config("HandoffLatch");
    int checks = 0;
    config.after_decoder_replaced = [&]() -> aa::core::Result<void> {
        ++checks;
        order.push_back("check");
        if (latch) return aa::Error{ErrorCode::restart_required};
        return {};
    };
    auto controller = DisplayController::attach(DisplayController::Deps{client.value(), factory, frames}, config);
    ASSERT_TRUE(controller);
    const auto socket = aa::ipc::video_socket_path_in(runtime.path());
    auto server = aa::ipc::VideoServer::listen(socket, {{}, aa::ipc::current_uid()});
    ASSERT_TRUE(server);
    std::optional<aa::ipc::VideoProducer> producer;
    std::thread accept([&] {
        auto accepted = server.value().accept_consumer(Milliseconds{1000});
        if (accepted) producer.emplace(std::move(accepted.value()));
    });
    ThreadGuard guard(accept);
    ASSERT_TRUE(controller.value().start_projection(socket));
    accept.join();
    ASSERT_TRUE(producer);
    const auto units = fixture_units();
    ASSERT_FALSE(units.empty());
    const auto send_idr = [&](std::uint64_t frame) {
        return producer->send_access_unit({frame, kTimestampBaseNs + frame * kFramePeriodNs, true,
                                           units.front().data, kCaps});
    };
    ASSERT_TRUE(send_idr(0));
    ASSERT_TRUE(controller.value().pump(Milliseconds{1000}));
    ASSERT_EQ(opens, 1);
    EXPECT_EQ(checks, 0); // a first open replaces nothing

    static_cast<void>(controller.value().reopen_at_next_idr());
    ASSERT_TRUE(send_idr(1));
    const auto switched = controller.value().pump(Milliseconds{1000});
    ASSERT_FALSE(switched.has_value());
    EXPECT_EQ(switched.error().code(), ErrorCode::restart_required);
    // Open-then-close order kept; the check comes after the old close.
    EXPECT_EQ(order, (std::vector<std::string>{"open", "open", "close_old", "check"}));
    EXPECT_EQ(closes, 2); // the old session and the refused new one
    EXPECT_EQ(submits, 1); // the IDR never reached the new decoder
    EXPECT_TRUE(controller.value().stop_projection());
}

TEST(DummyDisplayContractRender, ManagedPlanLookupRetriesAtIdrAndPreservesTheDecoder) {
    OwnedRuntime runtime;
    ASSERT_FALSE(runtime.path().empty());
    auto service = ServiceHarness::start();
    ASSERT_NE(service, nullptr);
    auto client = ControlBusClient::connect();
    ASSERT_TRUE(client);
    int opens = 0, closes = 0, submits = 0, eofs = 0;
    auto factory = [&](const aa::consumer::DecodeConfig&)
        -> aa::core::Result<std::unique_ptr<DecodeSession>> {
        ++opens;
        return std::unique_ptr<DecodeSession>(
            std::make_unique<RecordingSession>(&opens, &closes, &submits, &eofs));
    };
    RecordingFrameTarget frames;
    auto controller = DisplayController::attach(
        DisplayController::Deps{client.value(), factory, frames}, test_config("PlanRetry"));
    ASSERT_TRUE(controller);
    int lookups = 0;
    controller.value().defer_decode_until_video([&]() -> aa::core::Result<void> {
        switch (++lookups) {
        case 1: return aa::Error{ErrorCode::timeout};
        case 3: return aa::Error{ErrorCode::transport_io};
        default: return {};
        }
    });
    const auto socket = aa::ipc::video_socket_path_in(runtime.path());
    auto server = aa::ipc::VideoServer::listen(socket, {{}, aa::ipc::current_uid()});
    ASSERT_TRUE(server);
    std::optional<aa::ipc::VideoProducer> producer;
    std::thread accept([&] {
        auto accepted = server.value().accept_consumer(Milliseconds{1000});
        if (accepted) producer.emplace(std::move(accepted.value()));
    });
    ThreadGuard guard(accept);
    ASSERT_TRUE(controller.value().start_projection(socket));
    accept.join();
    ASSERT_TRUE(producer);
    const auto units = fixture_units();
    ASSERT_FALSE(units.empty());
    const auto send_idr = [&](std::uint64_t frame, aa::protocol::VideoProfile profile) {
        return producer->send_access_unit({frame, kTimestampBaseNs + frame * kFramePeriodNs, true,
                                           units.front().data, profile});
    };

    ASSERT_TRUE(send_idr(0, kCaps));
    ASSERT_TRUE(controller.value().pump(Milliseconds{1000}));
    EXPECT_EQ(lookups, 1);
    EXPECT_EQ(opens, 0);

    ASSERT_TRUE(send_idr(1, kCaps));
    ASSERT_TRUE(controller.value().pump(Milliseconds{1000}));
    EXPECT_EQ(opens, 1);
    EXPECT_EQ(submits, 1);

    const aa::protocol::VideoProfile changed{800, 480, 30};
    ASSERT_TRUE(send_idr(2, changed));
    ASSERT_TRUE(controller.value().pump(Milliseconds{1000}));
    EXPECT_EQ(lookups, 3);
    EXPECT_EQ(opens, 1);
    EXPECT_EQ(closes, 0);
    EXPECT_EQ(submits, 1);

    ASSERT_TRUE(send_idr(3, changed));
    ASSERT_TRUE(controller.value().pump(Milliseconds{1000}));
    EXPECT_EQ(lookups, 4);
    EXPECT_EQ(opens, 2);
    EXPECT_EQ(closes, 1);
    EXPECT_EQ(submits, 2);
    EXPECT_EQ(controller.value().state(), DisplayState::projecting);
    EXPECT_TRUE(controller.value().stop_projection());
}

TEST(DummyDisplayStartupReadiness, ConnectFailurePreservesOriginalErrorWhenRollbackRejected) {
    // Given: a different typed rollback failure and an owned, unbound video path.
    OwnedRuntime runtime;
    ASSERT_FALSE(runtime.path().empty());
    ScriptedReceiver::Script script;
    script["StopProjection"] = {ScriptedReply{.kind = ScriptedReply::Kind::error}};
    script["GetState"] = {ScriptedReply{.projecting = true}};
    auto receiver = ScriptedReceiver::start(script);
    ASSERT_NE(receiver, nullptr);
    auto client = ControlBusClient::connect();
    ASSERT_TRUE(client.has_value());
    int opens = 0, closes = 0, submits = 0, eofs = 0;
    auto factory = [&](const aa::consumer::DecodeConfig&)
        -> aa::core::Result<std::unique_ptr<DecodeSession>> {
        ++opens;
        return std::unique_ptr<DecodeSession>(
            std::make_unique<RecordingSession>(&opens, &closes, &submits, &eofs));
    };
    RecordingFrameTarget frames;
    auto controller = DisplayController::attach(
        DisplayController::Deps{client.value(), factory, frames}, test_config("ConnectRollbackReject"));
    ASSERT_TRUE(controller.has_value());
    // When: connect fails and rollback is rejected as illegal-transition.
    const auto started = controller.value().start_projection(
        aa::ipc::video_socket_path_in(runtime.path()));
    // Then: transport failure is preserved, helper closes once, inactivity is unconfirmed.
    ASSERT_FALSE(started.has_value());
    EXPECT_EQ(started.error().code(), ErrorCode::transport_unavailable);
    EXPECT_EQ(controller.value().state(), DisplayState::stop_failed);
    EXPECT_FALSE(controller.value().helper_started());
    EXPECT_EQ(opens, 1);
    EXPECT_EQ(closes, 1);
    EXPECT_EQ(receiver->count_calls("StopProjection"), 1U);
    EXPECT_EQ(receiver->count_calls("GetState"), 1U);
    controller.value().shutdown();
    EXPECT_EQ(closes, 1);
}

// ---------------------------------------------------------------------------
// Registration regressions (PR #36 fix round): the ControlBusClient
// registration lifecycle on the REAL bus against the test-only scripted
// receiver - failed registrations must unwind their name acquisition
// (malformed and withheld replies included), duplicate registrations must
// not disturb the existing name, and a successful unregister must release
// the name and permit re-registration. The name queueing assertions need the
// real daemon (fakes do not model daemon queues).
namespace {

std::unique_ptr<ControlBusClient> connected_client() {
    auto client = ControlBusClient::connect();
    if (!client.has_value()) {
        return nullptr;
    }
    return std::make_unique<ControlBusClient>(std::move(client.value()));
}

// A raw third-party connection used ONLY to probe real name ownership.
[[nodiscard]] bool third_party_can_own(const std::string& name) {
    auto probe = aa::ipc::dbus_adapter::BusConnection::connect_session();
    if (!probe.has_value()) {
        return false;
    }
    return probe.value().request_name(BusName{name}).has_value();
}

} // namespace

TEST(DummyDisplayRegistration, ReceiverLossReleasesMediaWithoutRemoteTeardown) {
    auto receiver = ScriptedReceiver::start({});
    ASSERT_NE(receiver, nullptr);
    auto client = ControlBusClient::connect();
    ASSERT_TRUE(client);
    const auto owner = client.value().receiver_owner();
    ASSERT_TRUE(owner && owner.value());

    BackpressureDecoderState decoder;
    RecordingFrameTarget frames;
    auto attached = DisplayController::attach(
        DisplayController::Deps{client.value(), backpressure_factory(decoder), frames},
        test_config("ReceiverLost"));
    ASSERT_TRUE(attached);
    auto& display = attached.value();
    EXPECT_TRUE(display.attached_to(*owner.value()));
    EXPECT_FALSE(display.attached_to(BusName{owner.value()->value + "0"}));
    EXPECT_NE(display.consumer(), aa::core::ConsumerId{});

    OwnedRuntime runtime;
    ASSERT_FALSE(runtime.path().empty());
    const auto socket = aa::ipc::video_socket_path_in(runtime.path());
    auto server = aa::ipc::VideoServer::listen(socket, aa::ipc::VideoServerOptions{{}, aa::ipc::current_uid()});
    ASSERT_TRUE(server);
    auto accept = std::async(std::launch::async, [&] {
        return server.value().accept_consumer(Milliseconds{5000});
    });
    ASSERT_TRUE(display.start_projection(socket));
    auto producer = accept.get();
    ASSERT_TRUE(producer);
    ASSERT_TRUE(display.helper_started());
    ASSERT_EQ(decoder.closes, 0);

    display.receiver_lost();
    EXPECT_EQ(display.state(), DisplayState::unavailable);
    EXPECT_EQ(display.consumer(), aa::core::ConsumerId{});
    EXPECT_FALSE(display.helper_started());
    EXPECT_FALSE(display.attached_to(*owner.value()));
    ::pollfd peer{producer.value().native_handle(), 0, 0};
    ASSERT_EQ(::poll(&peer, 1, 1000), 1);
    EXPECT_NE(peer.revents & POLLHUP, 0);

    display.receiver_lost();
    display.shutdown();
    EXPECT_EQ(decoder.closes, 1);
    EXPECT_EQ(receiver->count_calls("StopProjection"), 0U);
    EXPECT_EQ(receiver->count_calls("UnregisterConsumer"), 0U);
}

TEST(DummyDisplayRegistration, MalformedRegistrationReplyUnwindsTheName) {
    // Given: a scripted receiver whose RegisterConsumer reply carries
    // trailing bytes past the declared signature.
    ScriptedReceiver::Script script{};
    script["RegisterConsumer"] = {ScriptedReply{.kind = ScriptedReply::Kind::malformed,
                                                .consumer = 1}};
    auto receiver = ScriptedReceiver::start(script);
    ASSERT_NE(receiver, nullptr);
    auto client = connected_client();
    ASSERT_NE(client, nullptr);

    // When: the registration is answered with the malformed reply.
    const auto registered = client->register_consumer(BusName{"org.custom.DummyDisplayTestRegM"});

    // Then: the typed parse failure is reported and the just-acquired name
    // was unwound - a third party can own it while the failed client lives.
    ASSERT_FALSE(registered.has_value());
    EXPECT_EQ(registered.error().code(), ErrorCode::ipc_malformed_request);
    EXPECT_TRUE(third_party_can_own("org.custom.DummyDisplayTestRegM"));
}

TEST(DummyDisplayRegistration, WithheldRegistrationReplyUnwindsTheName) {
    // Given: a scripted receiver that reads RegisterConsumer and never
    // answers (the client meets the real BusIo read timeout).
    ScriptedReceiver::Script script{};
    script["RegisterConsumer"] = {ScriptedReply{.kind = ScriptedReply::Kind::withhold}};
    auto receiver = ScriptedReceiver::start(script);
    ASSERT_NE(receiver, nullptr);
    auto client = connected_client();
    ASSERT_NE(client, nullptr);

    // When: the registration reply never arrives.
    const auto registered = client->register_consumer(BusName{"org.custom.DummyDisplayTestRegW"});

    // Then: transport_io is reported and the name was unwound all the same.
    ASSERT_FALSE(registered.has_value());
    EXPECT_EQ(registered.error().code(), ErrorCode::transport_io);
    EXPECT_EQ(receiver->count_calls("RegisterConsumer"), 1U);
    EXPECT_TRUE(third_party_can_own("org.custom.DummyDisplayTestRegW"));
}

TEST(DummyDisplayRegistration, DuplicateRegistrationKeepsExistingNameAndUnregisterReleasesIt) {
    // Given: one successful registration holding its name.
    ScriptedReceiver::Script script{};
    script["UnregisterConsumer"] = {ScriptedReply{.kind = ScriptedReply::Kind::ok},
                                    ScriptedReply{.kind = ScriptedReply::Kind::error}};
    auto receiver = ScriptedReceiver::start(script);
    ASSERT_NE(receiver, nullptr);
    auto client = connected_client();
    ASSERT_NE(client, nullptr);
    const auto registered = client->register_consumer(BusName{"org.custom.DummyDisplayTestRegD"});
    ASSERT_TRUE(registered.has_value());

    // When: the SAME client attempts a second registration under a new name.
    const auto duplicate = client->register_consumer(BusName{"org.custom.DummyDisplayTestRegD2"});

    // Then: the duplicate is rejected BEFORE any remote RegisterConsumer or
    // name request, and the EXISTING name is untouched (still owned).
    ASSERT_FALSE(duplicate.has_value());
    EXPECT_EQ(duplicate.error().code(), ErrorCode::session_illegal_transition);
    EXPECT_EQ(receiver->count_calls("RegisterConsumer"), 1U);
    EXPECT_FALSE(third_party_can_own("org.custom.DummyDisplayTestRegD"));

    // When: the registration is unregistered successfully.
    ASSERT_TRUE(client->unregister_consumer().has_value());

    // Then: the tracked name is released (a third party can own it) and a
    // fresh registration is allowed again.
    EXPECT_TRUE(third_party_can_own("org.custom.DummyDisplayTestRegD"));
    const auto again = client->register_consumer(BusName{"org.custom.DummyDisplayTestRegD"});
    ASSERT_TRUE(again.has_value());
    EXPECT_EQ(receiver->count_calls("RegisterConsumer"), 2U);

    // When: a later unregister fails.
    const auto failed = client->unregister_consumer();

    // Then: the tracked name is RETAINED - a duplicate registration stays
    // rejected and the name stays owned.
    ASSERT_FALSE(failed.has_value());
    EXPECT_FALSE(third_party_can_own("org.custom.DummyDisplayTestRegD"));
    const auto still = client->register_consumer(BusName{"org.custom.DummyDisplayTestRegD3"});
    ASSERT_FALSE(still.has_value());
    EXPECT_EQ(still.error().code(), ErrorCode::session_illegal_transition);
}

#include "../../tools/dummy-display/pipeline_options.hpp"
TEST(DummyDisplayContractControl, PipelineOptionsValidateAndRefuseUnavailableModes) {
    aa::consumer::DecodeReport host;
    host.backends.push_back({"openh264dec",false,false,true,true,{}});
    PipelineOptions o;
    EXPECT_FALSE(check_pipeline(o,host));
    EXPECT_FALSE(parse_pipeline_option(o,"--decoder","typo"));

    // Combination validity (config_invalid) precedes host availability on non-NVIDIA hosts.
    o = {};
    ASSERT_TRUE(parse_pipeline_option(o,"--presentation","zerocopy"));
    auto refusal = check_pipeline(o,host);
    ASSERT_TRUE(refusal);
    EXPECT_EQ(refusal->code,ErrorCode::config_invalid);
    EXPECT_NE(refusal->message.find("zerocopy requires --decoder hardware"),std::string::npos);
    EXPECT_EQ(refusal->message.find("nvv4l2decoder"),std::string::npos);

    // Generic GPU presentation refusal on non-NVIDIA host must not mention zerocopy.
    o = {};
    ASSERT_TRUE(parse_pipeline_option(o,"--presentation","gpu"));
    refusal = check_pipeline(o,host);
    ASSERT_TRUE(refusal);
    EXPECT_EQ(refusal->code,ErrorCode::channel_decode_unavailable);
    EXPECT_NE(refusal->message.find("nvv4l2decoder"),std::string::npos);
    EXPECT_EQ(refusal->message.find("zerocopy"),std::string::npos);

    // Valid zerocopy + hardware combination checks host availability on non-NVIDIA host.
    o = {};
    ASSERT_TRUE(parse_pipeline_option(o,"--decoder","hardware"));
    ASSERT_TRUE(parse_pipeline_option(o,"--presentation","zerocopy"));
    refusal = check_pipeline(o,host);
    ASSERT_TRUE(refusal);
    EXPECT_EQ(refusal->code,ErrorCode::channel_decode_unavailable);
    EXPECT_NE(refusal->message.find("nvv4l2decoder"),std::string::npos);

    // Fallback codec refusal names actual codec(s) and missing element(s), not H.264.
    o = {};
    aa::consumer::DecodeReport h265_missing;
    h265_missing.codec = aa::protocol::VideoCodec::h265;
    h265_missing.software_path_available = false;
    h265_missing.software_path_cause = "h265parse absent; ";
    h265_missing.backends.push_back({"avdec_h265",false,false,false,false,"Element not found in GStreamer registry"});
    refusal = check_pipeline(o,h265_missing);
    ASSERT_TRUE(refusal);
    EXPECT_EQ(refusal->code,ErrorCode::channel_decode_unavailable);
    EXPECT_NE(refusal->message.find("h265"),std::string::npos);
    EXPECT_NE(refusal->message.find("h265parse"),std::string::npos);
    EXPECT_NE(refusal->message.find("avdec_h265"),std::string::npos);
    EXPECT_EQ(refusal->message.find("H.264"),std::string::npos);
    EXPECT_EQ(refusal->message.find("h264"),std::string::npos);

    aa::consumer::DecodeReport vp9_missing;
    vp9_missing.codec = aa::protocol::VideoCodec::vp9;
    vp9_missing.backends.push_back({"vp9dec",false,false,false,false,"Element not found in GStreamer registry"});
    const std::pair<aa::protocol::VideoCodec,aa::consumer::DecodeReport> multi[] = {
        {aa::protocol::VideoCodec::h265,h265_missing},{aa::protocol::VideoCodec::vp9,vp9_missing}};
    refusal = check_pipeline(o,multi);
    ASSERT_TRUE(refusal);
    EXPECT_EQ(refusal->code,ErrorCode::channel_decode_unavailable);
    EXPECT_NE(refusal->message.find("h265"),std::string::npos);
    EXPECT_NE(refusal->message.find("vp9"),std::string::npos);
    EXPECT_NE(refusal->message.find("vp9dec"),std::string::npos);

    o = {};
    ASSERT_TRUE(parse_pipeline_option(o,"--decoder","hardware"));
    refusal = check_pipeline(o,host);
    ASSERT_TRUE(refusal);
    EXPECT_EQ(refusal->code,ErrorCode::channel_decode_unavailable);
    EXPECT_NE(refusal->message.find("nvv4l2decoder"),std::string::npos);
    host.backends.push_back({"nvv4l2decoder",true,true,true,true,{}});
    EXPECT_FALSE(check_pipeline(o,host));
    o = {};
    ASSERT_TRUE(parse_pipeline_option(o,"--decoder","auto"));
    EXPECT_FALSE(check_pipeline(o,host));
    for (auto option : {"--presentation", "--media-thread"}) {
        o = {};
        ASSERT_TRUE(parse_pipeline_option(o,option,std::string_view{option} == "--presentation" ? "gpu" : "worker"));
        ASSERT_TRUE(check_pipeline(o,host));
        EXPECT_NE(check_pipeline(o,host)->message.find("not yet implemented"),std::string::npos);
    }
    o = {};
    ASSERT_TRUE(parse_pipeline_option(o,"--presentation","zerocopy"));
    EXPECT_EQ(check_pipeline(o,host)->code,ErrorCode::config_invalid);
}
TEST(DummyDisplayBackpressure, PhoneProfileCrossesVideoSocketAndReconfiguresDecoder) {
    BackpressureFixture fixture;
    ASSERT_TRUE(fixture.attach("NegotiatedVideoProfile"));
    aa::ipc::VideoAccessUnit unit{7,70,kTimestampBaseNs,true,{0,0,1,0x65,0x11}};
    unit.profile = VideoProfile{1920,1080,60};
    ASSERT_TRUE(fixture.start({unit}));
    ASSERT_TRUE(fixture.finish_feeding());
    ASSERT_TRUE(fixture.controller->pump(Milliseconds{0}));
    ASSERT_EQ(fixture.decoder.opened_configs.size(),2u);
    EXPECT_EQ(fixture.decoder.opened_configs.back().caps,*unit.profile);
    ASSERT_EQ(fixture.decoder.accepted.size(),1u);
    EXPECT_EQ(fixture.decoder.accepted.front().profile,unit.profile);
}
TEST(DummyDisplayBackpressure, ProfileReopenTimeoutIsVisibleAndRequestsAFreshIdr) {
    BackpressureFixture fixture;
    std::vector<std::string> diagnostics;
    ASSERT_TRUE(fixture.attach("ProfileReopenTimeout", {},
        [&](const std::string& line) { diagnostics.push_back(line); }));
    aa::ipc::VideoAccessUnit idr{7, 70, kTimestampBaseNs, true, {0, 0, 1, 0x65, 0x11}};
    idr.profile = VideoProfile{1920, 1080, 60};
    ASSERT_TRUE(fixture.start({idr}, /*keep_open=*/true));
    ASSERT_TRUE(fixture.finish_feeding());
    fixture.decoder.next_open_error = ErrorCode::channel_decode_timeout;
    const auto failed = fixture.controller->pump(Milliseconds{50});
    ASSERT_FALSE(failed);
    EXPECT_EQ(failed.error().code(), ErrorCode::channel_decode_timeout);
    EXPECT_FALSE(fixture.controller->decode_report().worker_fault);
    EXPECT_TRUE(fixture.decoder.accepted.empty());
    EXPECT_EQ(fixture.decoder.closes, 0U);
    EXPECT_TRUE(fixture.service->service->service().consume_idr_recovery_request());

    ASSERT_TRUE(fixture.live_producer->send_access_unit(
        {8, kTimestampBaseNs + 1, true, idr.payload, kCaps}));
    ASSERT_TRUE(fixture.controller->pump(Milliseconds{50}));
    ASSERT_EQ(fixture.decoder.accepted.size(), 1U);
    EXPECT_EQ(fixture.decoder.accepted.front().frame, 8U);
    EXPECT_EQ(fixture.decoder.opened_configs.size(), 2U);
    EXPECT_TRUE(std::any_of(diagnostics.begin(), diagnostics.end(), [](const std::string& line) {
        return line.find("\"event\":\"idr_recovered\"") != std::string::npos;
    }));

    ASSERT_TRUE(fixture.live_producer->send_access_unit(
        {9, kTimestampBaseNs + 2, true, idr.payload, idr.profile}));
    ASSERT_TRUE(fixture.controller->pump(Milliseconds{50}));
    ASSERT_EQ(fixture.decoder.accepted.size(), 2U);
    EXPECT_EQ(fixture.decoder.accepted.back().frame, 9U);
    EXPECT_EQ(fixture.decoder.opened_configs.size(), 3U);
    EXPECT_EQ(fixture.decoder.closes, 1U);
}

// #487: a zero-copy session opens the decoder device on its own thread, so the
// refusal arrives as a fault from pump() after the factory succeeded.
class DeferredOpenSession final : public DecodeSession {
public:
    struct State final {
        std::optional<ErrorCode> fault{};
        std::uint64_t show{};
        int closes{};
        aa::consumer::DecodeReport report{};
    };
    DeferredOpenSession(State& state, aa::consumer::DecodeConfig config) : state_(state), config_(std::move(config)) {
        state_.report = {};
        state_.report.deferred_open = true;
    }
    [[nodiscard]] aa::core::Result<void> submit(const aa::ipc::VideoAccessUnit& unit) override {
        submitted_ = unit.frame;
        return {};
    }
    [[nodiscard]] aa::core::Result<void> end_of_stream() override { return {}; }
    [[nodiscard]] aa::core::Result<std::size_t> pump(Milliseconds) override {
        if (state_.fault) {
            state_.report.worker_fault = state_.fault;
            return aa::Error{*state_.fault};
        }
        std::size_t shown = 0;
        for (; state_.show > 0; --state_.show, ++shown) {
            aa::consumer::DecodedFrame frame;
            frame.frame = submitted_;
            frame.width = config_.caps.width;
            frame.height = config_.caps.height;
            config_.on_frame(frame);
        }
        return shown;
    }
    [[nodiscard]] const aa::consumer::DecodeReport& report() const noexcept override { return state_.report; }
    void close() noexcept override { ++state_.closes; }

private:
    State& state_;
    aa::consumer::DecodeConfig config_;
    std::uint64_t submitted_{};
};

// A managed projection whose plan is zero copy or software, with IDRs sent by
// hand on one video connection.
class DeferredOpenFixture final {
public:
    [[nodiscard]] bool start(const std::string& name, bool managed = true) {
        service = ServiceHarness::start();
        auto connected = ControlBusClient::connect();
        if (!service || !connected) return false;
        client.emplace(std::move(connected.value()));
        auto config = test_config(name);
        config.clock = [this] { return now; };
        auto attached = DisplayController::attach(DisplayController::Deps{*client,
            [this](const aa::consumer::DecodeConfig& config) -> aa::core::Result<std::unique_ptr<DecodeSession>> {
                opened.push_back({zero_copy, config.caps});
                if (zero_copy) return std::unique_ptr<DecodeSession>(std::make_unique<DeferredOpenSession>(device, config));
                return std::unique_ptr<DecodeSession>(std::make_unique<BackpressureSession>(software));
            }, frames}, std::move(config));
        if (!attached) return false;
        controller.emplace(std::move(attached.value()));
        if (managed) {
            controller->defer_decode_until_video([this]() -> aa::core::Result<void> {
                zero_copy = plan_zero_copy;
                return {};
            });
        }
        const auto socket = aa::ipc::video_socket_path_in(runtime.path());
        auto listening = aa::ipc::VideoServer::listen(socket, {{}, aa::ipc::current_uid()});
        if (!listening) return false;
        server.emplace(std::move(listening.value()));
        std::thread accept([&] {
            auto accepted = server->accept_consumer(Milliseconds{1000});
            if (accepted) producer.emplace(std::move(accepted.value()));
        });
        const auto started = controller->start_projection(socket);
        accept.join();
        return started && producer;
    }
    [[nodiscard]] aa::core::Result<std::size_t> idr(VideoProfile caps) { return send(caps, true); }
    [[nodiscard]] aa::core::Result<std::size_t> send(VideoProfile caps, bool key) {
        ++frame;
        const std::vector<std::uint8_t> payload{0, 0, 1, 0x65, 0x11};
        if (!producer->send_access_unit({frame, kTimestampBaseNs + frame * kFramePeriodNs, key, payload, caps})) {
            return aa::Error{ErrorCode::transport_io};
        }
        return controller->pump(Milliseconds{1000});
    }

    struct Open final {
        bool zero_copy{};
        VideoProfile caps{};
    };
    std::chrono::steady_clock::time_point now{std::chrono::steady_clock::now()};
    OwnedRuntime runtime{};
    std::unique_ptr<ServiceHarness> service{};
    std::optional<ControlBusClient> client{};
    RecordingFrameTarget frames{};
    DeferredOpenSession::State device{};
    BackpressureDecoderState software{};
    std::vector<Open> opened{};
    bool plan_zero_copy{true};
    bool zero_copy{true};
    std::uint64_t frame{};
    std::optional<aa::ipc::VideoServer> server{};
    std::optional<aa::ipc::VideoProducer> producer{};
    std::optional<DisplayController> controller{};
};

constexpr VideoProfile kWide{1920, 1080, 60};

TEST(DummyDisplayContractRender, AZeroCopyFaultBeforeTheFirstPictureIsAFailedOpen) {
    DeferredOpenFixture fixture;
    ASSERT_TRUE(fixture.start("DeferredOpen"));
    fixture.device.fault = ErrorCode::channel_decode_unavailable;
    const auto failed = fixture.idr(kWide);
    ASSERT_FALSE(failed);
    EXPECT_EQ(failed.error().code(), ErrorCode::channel_decode_unavailable);
    // The projection and its video connection stay; nothing opens unasked.
    ASSERT_EQ(fixture.controller->state(), DisplayState::projecting);
    EXPECT_EQ(fixture.device.closes, 1);
    ASSERT_TRUE(fixture.idr(kWide));
    EXPECT_EQ(fixture.opened.size(), 1U);

    // The receiver planned software: it opens on the baseline stream, once.
    fixture.plan_zero_copy = false;
    static_cast<void>(fixture.controller->reopen_at_next_idr());
    ASSERT_TRUE(fixture.idr(kCaps));
    ASSERT_TRUE(fixture.idr(kCaps));
    ASSERT_EQ(fixture.opened.size(), 2U);
    EXPECT_FALSE(fixture.opened.back().zero_copy);
    EXPECT_EQ(fixture.opened.back().caps, kCaps);
    EXPECT_EQ(fixture.software.accepted.size(), 2U);
    EXPECT_TRUE(fixture.controller->stop_projection());
}

TEST(DummyDisplayContractRender, AZeroCopyFaultAfterAPictureStillStopsProjection) {
    DeferredOpenFixture fixture;
    ASSERT_TRUE(fixture.start("FaultAfterPicture"));
    fixture.device.show = 1;
    ASSERT_TRUE(fixture.idr(kWide));
    ASSERT_EQ(fixture.controller->frames_presented(), 1U);
    fixture.device.fault = ErrorCode::channel_decode_failed;
    ASSERT_FALSE(fixture.idr(kWide));
    EXPECT_EQ(fixture.controller->state(), DisplayState::idle);
}

TEST(DummyDisplayContractRender, AZeroCopyFaultThatNeedsARestartOrHasNoPlanStillStopsProjection) {
    for (const bool managed : {true, false}) {
        SCOPED_TRACE(managed);
        DeferredOpenFixture fixture;
        ASSERT_TRUE(fixture.start(managed ? "FaultRestart" : "FaultUnmanaged", managed));
        fixture.device.fault = managed ? ErrorCode::restart_required : ErrorCode::channel_decode_unavailable;
        ASSERT_FALSE(fixture.idr(kCaps));
        EXPECT_EQ(fixture.controller->state(), DisplayState::idle);
    }
}

TEST(DummyDisplayContractRender, ALiveSwitchToZeroCopyThatCannotOpenKeepsTheProjection) {
    DeferredOpenFixture fixture;
    fixture.plan_zero_copy = false;
    ASSERT_TRUE(fixture.start("DeferredSwitch"));
    ASSERT_TRUE(fixture.idr(kCaps));
    // Pictures the replaced decoder showed do not count for the new one.
    fixture.plan_zero_copy = true;
    fixture.device.show = 1;
    static_cast<void>(fixture.controller->reopen_at_next_idr());
    ASSERT_TRUE(fixture.idr(kCaps));
    ASSERT_EQ(fixture.controller->frames_presented(), 1U);
    static_cast<void>(fixture.controller->reopen_at_next_idr());
    fixture.device.fault = ErrorCode::channel_decode_unavailable;
    ASSERT_FALSE(fixture.idr(kCaps));
    ASSERT_EQ(fixture.opened.size(), 3U);
    EXPECT_EQ(fixture.controller->state(), DisplayState::projecting);

    fixture.plan_zero_copy = false;
    static_cast<void>(fixture.controller->reopen_at_next_idr());
    ASSERT_TRUE(fixture.idr(kCaps));
    EXPECT_FALSE(fixture.opened.back().zero_copy);
    EXPECT_EQ(fixture.controller->state(), DisplayState::projecting);
    EXPECT_TRUE(fixture.controller->stop_projection());
}

TEST(DummyDisplayContractRender, AFailedOpenThatASwitchAlreadyReplacesIsNotReported) {
    // The user applied another path before pump() saw the failure. Returning
    // it would report the old plan's failure against the new path.
    DeferredOpenFixture fixture;
    ASSERT_TRUE(fixture.start("SupersededOpen"));
    ASSERT_TRUE(fixture.idr(kWide));
    fixture.plan_zero_copy = false;
    static_cast<void>(fixture.controller->reopen_at_next_idr());
    static_cast<void>(fixture.service->service->service().consume_idr_recovery_request());
    fixture.device.fault = ErrorCode::channel_decode_unavailable;
    const auto pumped = fixture.controller->pump(Milliseconds{0});
    ASSERT_TRUE(pumped);
    EXPECT_EQ(pumped.value(), 0U);
    EXPECT_EQ(fixture.device.closes, 1);
    ASSERT_EQ(fixture.controller->state(), DisplayState::projecting);
    EXPECT_TRUE(fixture.service->service->service().consume_idr_recovery_request());

    ASSERT_TRUE(fixture.idr(kCaps));
    ASSERT_EQ(fixture.opened.size(), 2U);
    EXPECT_FALSE(fixture.opened.back().zero_copy);
    EXPECT_TRUE(fixture.controller->stop_projection());
}

TEST(DummyDisplayContractRender, AReopenWithoutADecoderKeepsAskingForAKeyframe) {
    DeferredOpenFixture fixture;
    ASSERT_TRUE(fixture.start("ReopenAsksAgain"));
    fixture.device.fault = ErrorCode::channel_decode_unavailable;
    ASSERT_FALSE(fixture.idr(kCaps));
    auto& service = fixture.service->service->service();
    fixture.now += std::chrono::seconds{10};
    static_cast<void>(service.consume_idr_recovery_request());
    ASSERT_TRUE(fixture.controller->pump(Milliseconds{0}));
    EXPECT_FALSE(service.consume_idr_recovery_request()); // refused: nothing to open

    fixture.plan_zero_copy = false;
    ASSERT_TRUE(fixture.controller->reopen_at_next_idr());
    EXPECT_TRUE(service.consume_idr_recovery_request());
    // That keyframe never comes. Ask again at the coordinator's rate, with
    // and without other video arriving.
    ASSERT_TRUE(fixture.controller->pump(Milliseconds{0}));
    EXPECT_FALSE(service.consume_idr_recovery_request());
    fixture.now += aa::ipc::kIdrRequestMinInterval;
    ASSERT_TRUE(fixture.controller->pump(Milliseconds{0}));
    EXPECT_TRUE(service.consume_idr_recovery_request());
    fixture.now += aa::ipc::kIdrRequestMinInterval;
    ASSERT_FALSE(fixture.send(kCaps, false));
    EXPECT_TRUE(service.consume_idr_recovery_request());

    ASSERT_TRUE(fixture.idr(kCaps));
    ASSERT_EQ(fixture.opened.size(), 2U);
    fixture.now += std::chrono::seconds{10};
    ASSERT_TRUE(fixture.controller->pump(Milliseconds{0}));
    EXPECT_FALSE(service.consume_idr_recovery_request()); // open: no more requests
    EXPECT_TRUE(fixture.controller->stop_projection());
}

TEST(DummyDisplayContractRender, ARefusalReportReopensOnceAndOnlyAfterTheReceiverAcceptsIt) {
    constexpr std::uint64_t projection = 42;
    VideoPathReportQueue::Clock::time_point now{std::chrono::seconds{100}};
    const auto clock = [&] { return now; };
    std::optional<ErrorCode> failure;
    const auto send = [&](std::uint64_t, std::string_view, std::string_view) -> aa::core::Result<void> {
        if (failure) return aa::Error{*failure};
        return {};
    };
    const auto refuse = [&](VideoPathReportQueue& reports) {
        return reports.update(projection, "", "runtime_missing", true);
    };
    VideoPathReportQueue reports;
    ASSERT_TRUE(refuse(reports));
    failure = ErrorCode::timeout;
    ASSERT_FALSE(reports.flush(projection, clock, send));
    EXPECT_FALSE(reports.take_reopen()); // the report is retried
    failure.reset();
    now += VideoPathReportQueue::kRetryInterval;
    ASSERT_TRUE(reports.flush(projection, clock, send));
    EXPECT_TRUE(reports.take_reopen());
    EXPECT_FALSE(reports.take_reopen());

    // Rejected: the plan is still zero copy, so reopening would loop.
    VideoPathReportQueue rejected;
    ASSERT_TRUE(refuse(rejected));
    failure = ErrorCode::session_illegal_transition;
    ASSERT_FALSE(rejected.flush(projection, clock, send));
    EXPECT_FALSE(rejected.take_reopen());
    failure.reset();

    // "Apply now" resets the queue. The old fallback must not reopen the
    // decoder that the new path has just opened.
    VideoPathReportQueue applied;
    ASSERT_TRUE(refuse(applied));
    applied.reset();
    ASSERT_TRUE(applied.flush(projection, clock, send));
    EXPECT_FALSE(applied.take_reopen());
    ASSERT_TRUE(applied.update(projection, "software", ""));
    ASSERT_TRUE(applied.flush(projection, clock, send));
    EXPECT_FALSE(applied.take_reopen());
}

TEST(DummyDisplayContractRender, NegotiatedFrameDimensionsReplaceLegacyDisplaySize) {
    static_cast<void>(qt_app());
    CountingInputSink input;
    aa::display::qt_adapter::ProjectionWidget widget(input,kCaps);
    aa::consumer::DecodedFrame frame{1,1,1000,800,480,std::vector<std::uint8_t>(800*480*3/2,128)};
    widget.on_frame(frame);
    static_cast<void>(widget.grab());
    EXPECT_EQ(widget.frames_painted(),1u);
    static_cast<void>(widget.grab()); // each status request grabs: a frozen picture must not count
    EXPECT_EQ(widget.frames_painted(),1u);
    frame.frame = 2;
    widget.on_frame(frame);
    static_cast<void>(widget.grab());
    EXPECT_EQ(widget.frames_painted(),2u);
}

TEST(DummyDisplayBackpressure, ConsumerAwaitingIdrTriggersRateLimitedDbusRecoveryAndEmitsLatency) {
    std::vector<std::string> diagnostics;
    auto now = std::chrono::steady_clock::time_point{std::chrono::seconds{20}};
    BackpressureFixture fixture;
    ASSERT_TRUE(fixture.attach(
        "ConsumerIdrRecovery", {},
        [&diagnostics](const std::string& line) { diagnostics.push_back(line); },
        [&now] { return now; }));

    aa::ipc::VideoAccessUnit idr{1, 10, kTimestampBaseNs, true, {0, 0, 1, 0x65, 0x11}};
    idr.profile = VideoProfile{1920, 1080, 60};
    ASSERT_TRUE(fixture.start({idr}, /*keep_open=*/true));

    // Pump until initial IDR is consumed; verify consumer socket buffer diagnostic emitted.
    ASSERT_TRUE(fixture.controller->pump(Milliseconds{50}));
    EXPECT_FALSE(fixture.service->service->service().consume_idr_recovery_request());
    EXPECT_GE(std::count_if(diagnostics.begin(), diagnostics.end(), [](const std::string& s) {
        return s.find("\"event\":\"video_socket_buffer\"") != std::string::npos &&
               s.find("\"side\":\"consumer\"") != std::string::npos;
    }), 1);

    // Enter awaiting_idr: DisplayController requests IDR over D-Bus immediately.
    fixture.decoder.report.awaiting_idr = true;
    ASSERT_TRUE(fixture.controller->pump(Milliseconds{0}));
    EXPECT_TRUE(fixture.service->service->service().consume_idr_recovery_request());
    const auto requested_at = std::find(diagnostics.begin(), diagnostics.end(),
        "{\"event\":\"idr_requested\",\"source\":\"consumer\",\"reason\":\"decode_awaiting_idr\"}");
    EXPECT_NE(requested_at, diagnostics.end());
    // #90 review 4: the wait transition itself is logged, before (and
    // independent of) any request outcome, so a wait whose requests all fail
    // still opens an episode for the drive-smoke gate.
    const std::string wait_started =
        "{\"event\":\"idr_wait_started\",\"source\":\"consumer\",\"reason\":\"decode_awaiting_idr\"}";
    const auto started_at = std::find(diagnostics.begin(), diagnostics.end(), wait_started);
    ASSERT_NE(started_at, diagnostics.end());
    EXPECT_LT(started_at, requested_at);

    // Inside 250 ms cooldown window: no duplicate D-Bus request.
    now += std::chrono::milliseconds{100};
    ASSERT_TRUE(fixture.controller->pump(Milliseconds{0}));
    EXPECT_FALSE(fixture.service->service->service().consume_idr_recovery_request());

    // At +250 ms: second IDR request is sent.
    now += std::chrono::milliseconds{150};
    ASSERT_TRUE(fixture.controller->pump(Milliseconds{0}));
    EXPECT_TRUE(fixture.service->service->service().consume_idr_recovery_request());

    // Decode exits awaiting_idr after IDR delivery: idr_recovered emits total latency.
    now += std::chrono::milliseconds{150};
    fixture.decoder.report.awaiting_idr = false;
    ASSERT_TRUE(fixture.controller->pump(Milliseconds{0}));
    EXPECT_NE(std::find(diagnostics.begin(), diagnostics.end(),
                        "{\"event\":\"idr_recovered\",\"source\":\"consumer\",\"latency_ms\":400,\"episode_requests\":2,\"total_requests\":2}"),
              diagnostics.end());

    // Episode 2 starts only 50 ms after the last request (+250 ms): 250 ms cooldown holds across episodes.
    now += std::chrono::milliseconds{50};
    fixture.decoder.report.awaiting_idr = true;
    ASSERT_TRUE(fixture.controller->pump(Milliseconds{0}));
    EXPECT_FALSE(fixture.service->service->service().consume_idr_recovery_request());
    // The second wait opens with no request sent yet: still logged.
    EXPECT_EQ(std::count(diagnostics.begin(), diagnostics.end(), wait_started), 2);

    // At +250 ms from episode 1's last request (+50 + 50 ms here), episode 2 sends its first request.
    now += std::chrono::milliseconds{50};
    ASSERT_TRUE(fixture.controller->pump(Milliseconds{0}));
    EXPECT_TRUE(fixture.service->service->service().consume_idr_recovery_request());

    now += std::chrono::milliseconds{100};
    fixture.decoder.report.awaiting_idr = false;
    ASSERT_TRUE(fixture.controller->pump(Milliseconds{0}));
    EXPECT_NE(std::find(diagnostics.begin(), diagnostics.end(),
                        "{\"event\":\"idr_recovered\",\"source\":\"consumer\",\"latency_ms\":150,\"episode_requests\":1,\"total_requests\":3}"),
              diagnostics.end());

    if (fixture.live_producer.has_value()) {
        fixture.live_producer->close();
    }
    ASSERT_TRUE(fixture.finish_feeding());
}

TEST(DummyDisplayBackpressure, ConsumerRequestsIdrWhenWaitingPastStartupGraceBeforeFirstUnit) {
    std::vector<std::string> diagnostics;
    auto now = std::chrono::steady_clock::time_point{std::chrono::seconds{30}};
    BackpressureFixture fixture;
    ASSERT_TRUE(fixture.attach(
        "ConsumerStartupGrace", {},
        [&diagnostics](const std::string& line) { diagnostics.push_back(line); },
        [&now] { return now; }));

    // Phone sent no IDR to this consumer yet (e.g., initial IDR arrived before attach).
    ASSERT_TRUE(fixture.start({}, /*keep_open=*/true));
    ASSERT_TRUE(fixture.controller->pump(Milliseconds{0}));
    EXPECT_FALSE(fixture.service->service->service().consume_idr_recovery_request());

    // At kIdrStartupGrace - 1 ms, still inside grace window: no request.
    now += aa::ipc::kIdrStartupGrace - std::chrono::milliseconds{1};
    ASSERT_TRUE(fixture.controller->pump(Milliseconds{0}));
    EXPECT_FALSE(fixture.service->service->service().consume_idr_recovery_request());

    // At exact kIdrStartupGrace (+1 ms): emits the startup-grace IDR request.
    now += std::chrono::milliseconds{1};
    ASSERT_TRUE(fixture.controller->pump(Milliseconds{0}));
    EXPECT_TRUE(fixture.service->service->service().consume_idr_recovery_request());
    EXPECT_EQ(std::count(diagnostics.begin(), diagnostics.end(),
                         "{\"event\":\"idr_requested\",\"source\":\"consumer\",\"reason\":\"video_consumer_waiting_idr\"}"),
              1);

    // Repeated same-time pump() is rate-limited and emits no second request.
    ASSERT_TRUE(fixture.controller->pump(Milliseconds{0}));
    EXPECT_FALSE(fixture.service->service->service().consume_idr_recovery_request());
    EXPECT_EQ(std::count(diagnostics.begin(), diagnostics.end(),
                         "{\"event\":\"idr_requested\",\"source\":\"consumer\",\"reason\":\"video_consumer_waiting_idr\"}"),
              1);

    if (fixture.live_producer.has_value()) {
        fixture.live_producer->close();
    }
    ASSERT_TRUE(fixture.finish_feeding());
}

TEST(DummyDisplayBackpressure, InitialIdrBeforeStartupGraceClearsWaitingState) {
    std::vector<std::string> diagnostics;
    auto now = std::chrono::steady_clock::time_point{std::chrono::seconds{40}};
    BackpressureFixture fixture;
    ASSERT_TRUE(fixture.attach(
        "ConsumerPreGraceIdr", {},
        [&diagnostics](const std::string& line) { diagnostics.push_back(line); },
        [&now] { return now; }));

    aa::ipc::VideoAccessUnit idr{1, 10, kTimestampBaseNs, true, {0, 0, 1, 0x65, 0x11}};
    idr.profile = VideoProfile{1920, 1080, 60};
    ASSERT_TRUE(fixture.start({idr}, /*keep_open=*/true));
    ASSERT_TRUE(fixture.controller->pump(Milliseconds{50}));
    EXPECT_FALSE(fixture.service->service->service().consume_idr_recovery_request());

    now += aa::ipc::kIdrStartupGrace + std::chrono::seconds{1};
    ASSERT_TRUE(fixture.controller->pump(Milliseconds{0}));
    EXPECT_FALSE(fixture.service->service->service().consume_idr_recovery_request());
    EXPECT_EQ(std::count(diagnostics.begin(), diagnostics.end(),
                         "{\"event\":\"idr_requested\",\"source\":\"consumer\",\"reason\":\"video_consumer_waiting_idr\"}"),
              0);

    if (fixture.live_producer.has_value()) {
        fixture.live_producer->close();
    }
    ASSERT_TRUE(fixture.finish_feeding());
}

TEST(DummyDisplayBackpressure, ConsumerSuppressesIdrRecoveryWhenNotProjecting) {
    OwnedRuntime runtime;
    ASSERT_FALSE(runtime.path().empty());
    ScriptedReceiver::Script script{};
    script["StartProjection"] = {ScriptedReply{.kind = ScriptedReply::Kind::ok}};
    script["StopProjection"] = {ScriptedReply{.kind = ScriptedReply::Kind::error}};
    script["GetState"] = {ScriptedReply{.consumer = 1, .projecting = true}};
    auto receiver = ScriptedReceiver::start(script);
    ASSERT_NE(receiver, nullptr);

    auto server_socket = aa::ipc::video_socket_path_in(runtime.path());
    auto server = aa::ipc::VideoServer::listen(
        server_socket, aa::ipc::VideoServerOptions{{}, aa::ipc::current_uid()});
    ASSERT_TRUE(server.has_value());
    std::optional<aa::ipc::VideoProducer> producer;
    std::thread acceptor([&] {
        auto accepted = server.value().accept_consumer(Milliseconds{5000});
        if (accepted.has_value()) {
            producer.emplace(std::move(accepted.value()));
        }
    });

    auto client = ControlBusClient::connect();
    ASSERT_TRUE(client.has_value());
    BackpressureDecoderState decoder{};
    RecordingFrameTarget frames{};
    auto config = test_config("ConsumerSuppressIdr");
    auto controller = DisplayController::attach(
        DisplayController::Deps{client.value(), backpressure_factory(decoder), frames},
        std::move(config));
    ASSERT_TRUE(controller.has_value());
    ASSERT_TRUE(controller.value().start_projection(server_socket).has_value());
    acceptor.join();
    ASSERT_TRUE(producer.has_value());

    // StopProjection fails -> state becomes DisplayState::stop_failed (not projecting).
    ASSERT_FALSE(controller.value().stop_projection().has_value());
    ASSERT_EQ(controller.value().state(), DisplayState::stop_failed);

    decoder.report.awaiting_idr = true;
    ASSERT_TRUE(controller.value().pump(Milliseconds{0}));
    EXPECT_EQ(receiver->count_calls("RequestIdrRecovery"), 0u);

    producer->close();
    controller.value().shutdown();
    server.value().close();
}

static void check_dbus_idr_retries(bool idle_link) {
    OwnedRuntime runtime;
    ASSERT_FALSE(runtime.path().empty());
    ScriptedReceiver::Script script{};
    script["StartProjection"] = {ScriptedReply{.kind = ScriptedReply::Kind::ok}};
    const ScriptedReply refusal{.kind = ScriptedReply::Kind::error,
        .error_name = idle_link ? "org.custom.AndroidAutoReceiver1.Error.IllegalTransition"
                                : "org.freedesktop.DBus.Error.Failed"};
    script["RequestIdrRecovery"] = {refusal, refusal, ScriptedReply{.kind = ScriptedReply::Kind::ok}};
    auto receiver = ScriptedReceiver::start(script);
    ASSERT_NE(receiver, nullptr);

    auto server_socket = aa::ipc::video_socket_path_in(runtime.path());
    auto server = aa::ipc::VideoServer::listen(
        server_socket, aa::ipc::VideoServerOptions{{}, aa::ipc::current_uid()});
    ASSERT_TRUE(server.has_value());
    std::optional<aa::ipc::VideoProducer> producer;
    std::thread acceptor([&] {
        auto accepted = server.value().accept_consumer(Milliseconds{5000});
        if (accepted.has_value()) {
            producer.emplace(std::move(accepted.value()));
        }
    });

    auto client = ControlBusClient::connect();
    ASSERT_TRUE(client.has_value());
    BackpressureDecoderState decoder{};
    RecordingFrameTarget frames{};
    auto now = std::chrono::steady_clock::time_point{std::chrono::seconds{50}};
    std::vector<std::string> diagnostics;
    auto config = test_config("ConsumerDbusFailThrottle");
    config.on_diagnostic = [&diagnostics](const std::string& line) {
        diagnostics.push_back(line);
    };
    config.clock = [&now] { return now; };
    auto controller = DisplayController::attach(
        DisplayController::Deps{client.value(), backpressure_factory(decoder), frames},
        std::move(config));
    ASSERT_TRUE(controller.has_value());
    ASSERT_TRUE(controller.value().start_projection(server_socket).has_value());
    acceptor.join();
    ASSERT_TRUE(producer.has_value());

    // Enter awaiting_idr: first D-Bus call fails; 24 pumps within 250 ms make no extra calls.
    decoder.report.awaiting_idr = true;
    ASSERT_TRUE(controller.value().pump(Milliseconds{0}));
    EXPECT_EQ(receiver->count_calls("RequestIdrRecovery"), 1u);
    for (int i = 0; i < 24; ++i) {
        now += std::chrono::milliseconds{10};
        ASSERT_TRUE(controller.value().pump(Milliseconds{0}));
    }
    EXPECT_EQ(receiver->count_calls("RequestIdrRecovery"), 1u);
    EXPECT_EQ(std::count(diagnostics.begin(), diagnostics.end(),
                         "{\"event\":\"idr_requested\",\"source\":\"consumer\",\"reason\":\"decode_awaiting_idr\"}"),
              0);

    // At +250 ms: second D-Bus call runs (and fails).
    now += std::chrono::milliseconds{10};
    ASSERT_TRUE(controller.value().pump(Milliseconds{0}));
    EXPECT_EQ(receiver->count_calls("RequestIdrRecovery"), 2u);
    EXPECT_EQ(std::count(diagnostics.begin(), diagnostics.end(),
                         "{\"event\":\"idr_requested\",\"source\":\"consumer\",\"reason\":\"decode_awaiting_idr\"}"),
              0);

    // Idle requests keep the normal interval while the phone connects.
    // Other failures back off. Neither refusal is counted as a request.
    now += std::chrono::milliseconds{249};
    ASSERT_TRUE(controller.value().pump(Milliseconds{0}));
    EXPECT_EQ(receiver->count_calls("RequestIdrRecovery"), 2u);
    now += std::chrono::milliseconds{idle_link ? 1 : 251};
    ASSERT_TRUE(controller.value().pump(Milliseconds{0}));
    EXPECT_EQ(receiver->count_calls("RequestIdrRecovery"), 3u);
    EXPECT_EQ(std::count(diagnostics.begin(), diagnostics.end(),
                         "{\"event\":\"idr_requested\",\"source\":\"consumer\",\"reason\":\"decode_awaiting_idr\"}"),
              1);

    now += std::chrono::milliseconds{50};
    decoder.report.awaiting_idr = false;
    ASSERT_TRUE(controller.value().pump(Milliseconds{0}));
    EXPECT_NE(std::find(diagnostics.begin(), diagnostics.end(),
                        aa::ipc::idr_recovered_json("consumer", idle_link ? 550 : 800, 1, 1)),
              diagnostics.end());

    producer->close();
    controller.value().shutdown();
    server.value().close();
}

TEST(DummyDisplayBackpressure, ConsumerThrottlesPersistentDbusIdrRecoveryFailure) {
    ASSERT_NO_FATAL_FAILURE(check_dbus_idr_retries(false));
}

TEST(DummyDisplayBackpressure, ConsumerSuppressesIdrRequestLogsUntilTheLinkIsActive) {
    ASSERT_NO_FATAL_FAILURE(check_dbus_idr_retries(true));
}
