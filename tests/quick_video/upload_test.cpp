// SPDX-License-Identifier: GPL-3.0-or-later
#include "LatestUse.hpp"
#include "UploadColour.hpp"
#include "qt_adapter/VideoItem.hpp"
#include "../../tools/dummy-display/render_fault_exit.hpp"

#include <QElapsedTimer>
#include <QGuiApplication>
#include <QOpenGLShaderProgram>
#include <QQuickWindow>
#include <QProcess>
#include <QScreen>
#include <QThread>
#include <QWidget>
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <functional>
#include <future>
#include <thread>
#include <mutex>
#include <vector>

namespace {

constexpr auto teardown_case_env = "AA_TEST_UPLOAD_TEARDOWN";
constexpr auto stall_shader_env = "AA_TEST_UPLOAD_STALL_SHADER_DELETE";
// Test-only: one watched GL call in the shader child's warm-up runs past the
// driver deadline, as a slow software-GL runner can (#298 CI).
constexpr auto slow_warmup_env = "AA_TEST_UPLOAD_SLOW_WARMUP";
// A child whose renderer faulted before its injected stall began: the
// precondition failed, not the behaviour under test.
constexpr int kFaultBeforeStallExit = 77;
std::atomic<bool> stall_started{false};

[[noreturn]] void block_teardown(const char* marker) {
    stall_started = true;
    std::puts(marker);
    std::fflush(stdout);
    for (;;) { QThread::sleep(10); }
}

} // namespace

// Attach the stall to the upload program's actual destructor. The "corner"
// attribute identifies this shader without adding a hook to the renderer.
void QOpenGLShaderProgram::bindAttributeLocation(const char* name, int location) {
    using Bind = void (*)(QOpenGLShaderProgram*, const char*, int);
    static const auto bind = reinterpret_cast<Bind>(
        dlsym(RTLD_NEXT, "_ZN20QOpenGLShaderProgram21bindAttributeLocationEPKci"));
    bind(this, name, location);
    if (qEnvironmentVariable(teardown_case_env) == "shader" && std::strcmp(name, "corner") == 0 &&
        qEnvironmentVariableIsSet(slow_warmup_env) && !qEnvironmentVariableIsSet(stall_shader_env)) {
        QThread::msleep(700); // inside initialize's watched driver call
    }
    if (qEnvironmentVariable(teardown_case_env) == "shader" && std::strcmp(name, "corner") == 0) {
        QObject::connect(this, &QObject::destroyed, qApp, [] {
            if (qEnvironmentVariableIsSet(stall_shader_env)) { block_teardown("shader_destruction_blocked"); }
        }, Qt::DirectConnection);
    }
}

namespace aa::display {

struct TelemetryWriterTestAccess {
    static std::mutex& mutex(TelemetryWriter& writer) { return writer.state_->mutex; }
};

} // namespace aa::display

namespace aa::display::quick_video {

// #290: the scene's pacing clock and its watchdog checkpoint.
struct UploadSceneTestAccess {
    static void set_clock(UploadScene& scene, std::function<std::uint64_t()> clock) {
        scene.clock_ = std::move(clock);
    }
    static std::uint64_t frames_expected(const UploadScene& scene) { return scene.frames_expected_; }
};

namespace {

TEST(UploadScenePacing, TokensAndTimesOnlyWhilePacingAndSupersessionAtTheExchange) {
    // #290 item 3: with no pacing log, publish takes no pacing token or time.
    // With one, a mailbox supersession is stamped at the exchange - before
    // publish arms the watchdog for the replacement - and names it.
    std::vector<UploadEvent> events;
    auto scene = std::make_shared<UploadScene>([&](const UploadEvent& event) { events.push_back(event); });
    std::uint64_t ticks = 1'000'000;
    std::vector<std::uint64_t> expected_at_tick; // watchdog checkpoint per clock read
    UploadSceneTestAccess::set_clock(*scene, [&, raw = scene.get()] {
        expected_at_tick.push_back(UploadSceneTestAccess::frames_expected(*raw));
        return ++ticks;
    });
    scene->set_visible(true);
    const auto frame = [](std::uint64_t id) {
        consumer::DecodedFrame decoded;
        decoded.upload = std::make_shared<consumer::UploadFrame>();
        decoded.frame = id;
        decoded.timestamp_ns = id * 1000;
        return decoded;
    };
    EXPECT_EQ(scene->publish(frame(1)), 0U);
    EXPECT_EQ(scene->publish(frame(2)), 0U);
    ASSERT_EQ(events.size(), 1U);
    EXPECT_EQ(events[0].stage, UploadEvent::Stage::superseded);
    EXPECT_EQ(events[0].frame.frame, 1U);
    EXPECT_EQ(events[0].observed_ns, 0U);
    EXPECT_EQ(events[0].publication, 0U);
    EXPECT_EQ(events[0].by_publication, 0U);
    EXPECT_EQ(events[0].by_frame, 0U);
    EXPECT_TRUE(expected_at_tick.empty()); // no clock reads while off

    scene->set_pacing(true);
    const auto expected_before = UploadSceneTestAccess::frames_expected(*scene);
    const auto third = scene->publish(frame(3));
    EXPECT_NE(third, 0U);
    ASSERT_EQ(events.size(), 2U);
    EXPECT_EQ(events[1].frame.frame, 2U);
    EXPECT_EQ(events[1].publication, 0U); // published before pacing began
    EXPECT_EQ(events[1].by_publication, third);
    EXPECT_EQ(events[1].by_frame, 3U);
    EXPECT_EQ(events[1].by_timestamp_ns, 3000U);
    // One clock read, taken before this publish armed the watchdog.
    ASSERT_EQ(expected_at_tick.size(), 1U);
    EXPECT_EQ(events[1].observed_ns, 1'000'001U);
    EXPECT_EQ(expected_at_tick[0], expected_before);
    EXPECT_EQ(UploadSceneTestAccess::frames_expected(*scene), expected_before + 1);

    const auto fourth = scene->publish(frame(4));
    ASSERT_EQ(events.size(), 3U);
    EXPECT_EQ(events[2].publication, third);
    EXPECT_EQ(events[2].by_publication, fourth);
    EXPECT_GT(fourth, third);
    ASSERT_EQ(expected_at_tick.size(), 2U);
    EXPECT_EQ(expected_at_tick[1], expected_before + 1);

    scene->clear();
    ASSERT_EQ(events.size(), 4U);
    EXPECT_EQ(events[3].stage, UploadEvent::Stage::dropped);
    EXPECT_EQ(events[3].publication, fourth);
    EXPECT_EQ(events[3].observed_ns, 1'000'003U);

    scene->set_pacing(false);
    EXPECT_EQ(scene->publish(frame(5)), 0U);
    scene->set_visible(false);
    ASSERT_EQ(events.size(), 5U);
    EXPECT_EQ(events[4].stage, UploadEvent::Stage::hidden);
    EXPECT_EQ(events[4].observed_ns, 0U);
    EXPECT_EQ(events[4].publication, 0U);
    EXPECT_EQ(expected_at_tick.size(), 3U);
}

TEST(UploadPolicy, LatestPassMustBeCoveredBeforeTextureReuse) {
    enum class Fence { pending, covered, errored };
    LatestUse<std::shared_ptr<Fence>> texture;
    const auto signalled = [](const auto& fence) { return *fence == Fence::covered; };
    EXPECT_TRUE(texture.reusable(signalled));
    texture.begin();
    EXPECT_FALSE(texture.reusable(signalled));
    const auto first = std::make_shared<Fence>(Fence::pending);
    texture.cover(first);
    EXPECT_FALSE(texture.reusable(signalled));
    *first = Fence::covered;
    EXPECT_TRUE(texture.reusable(signalled));
    texture.begin(); // Redraw invalidates the earlier signalled fence.
    EXPECT_FALSE(texture.reusable(signalled));
    texture.cover({});
    EXPECT_FALSE(texture.reusable(signalled));
    const auto last = std::make_shared<Fence>(Fence::errored);
    texture.cover(last);
    EXPECT_FALSE(texture.reusable(signalled));
    *last = Fence::covered;
    EXPECT_TRUE(texture.reusable(signalled));
}

TEST(UploadPolicy, MatrixAndRangeConstants) {
    using consumer::YuvMatrix;
    using consumer::YuvRange;
    const auto sd = upload_transform(YuvMatrix::bt601, YuvRange::full, 720);
    EXPECT_FLOAT_EQ(sd.offset[0], 0.0F);
    EXPECT_FLOAT_EQ(sd.offset[1], 128.0F / 255.0F);
    EXPECT_FLOAT_EQ(sd.red[0], 1.0F);
    EXPECT_NEAR(sd.red[2], 1.402F, 0.00001F);
    EXPECT_NEAR(sd.green[1], -0.344136F, 0.00001F);
    EXPECT_NEAR(sd.green[2], -0.714136F, 0.00001F);
    EXPECT_NEAR(sd.blue[1], 1.772F, 0.00001F);
    const auto hd = upload_transform(YuvMatrix::bt709, YuvRange::limited, 480);
    EXPECT_FLOAT_EQ(hd.offset[0], 16.0F / 255.0F);
    EXPECT_FLOAT_EQ(hd.red[0], 255.0F / 219.0F);
    EXPECT_NEAR(hd.red[2], 1.792741F, 0.00001F);
    EXPECT_NEAR(hd.green[1], -0.213249F, 0.00001F);
    EXPECT_NEAR(hd.green[2], -0.532909F, 0.00001F);
    EXPECT_NEAR(hd.blue[1], 2.112402F, 0.00001F);
    EXPECT_EQ(upload_transform(YuvMatrix::unspecified, YuvRange::unspecified, 720).red, hd.red);
    EXPECT_EQ(upload_transform(YuvMatrix::unspecified, YuvRange::full, 719).blue, sd.blue);
}

TEST(UploadPixels, BlockedPassFaultsBeforeFirstFenceAndRejectsMoreFrames) {
    using namespace std::chrono_literals;
    std::atomic<unsigned> faults{0};
    std::atomic<unsigned> uploads{0};
    std::atomic<unsigned> rejected{0};
    std::atomic<const char*> cause{};
    std::atomic<std::int64_t> fault_ms{};
    bool block_next_pass = false;
    QElapsedTimer elapsed;
    QQuickWindow window;
    window.setGeometry(0, 0, 4, 4);
    VideoItem item(window.contentItem());
    item.setSize(QSizeF(4, 4));
    item.enable_upload([&](const UploadEvent& event) {
        uploads += event.gl_uploads;
        if (event.stage == UploadEvent::Stage::fault) {
            cause = event.reason;
            fault_ms = elapsed.elapsed();
            ++faults;
        } else if (event.stage == UploadEvent::Stage::failed && event.reason) {
            ++rejected;
        }
    });
    QObject::connect(&window, &QQuickWindow::beforeRendering, &window, [&] {
        if (std::exchange(block_next_pass, false)) {
            // The GUI/render loop is on one thread in this fixture. The
            // watchdog and its fault observer must still make progress.
            QThread::msleep(700);
        }
    }, Qt::DirectConnection);
    window.show();
    elapsed.start();
    while (!window.isExposed() && elapsed.elapsed() < 3000) {
        QGuiApplication::processEvents();
        QThread::msleep(5);
    }
    ASSERT_TRUE(window.isExposed());
    consumer::DecodedFrame frame;
    frame.upload = std::make_shared<consumer::UploadFrame>();
    item.publish(frame);
    item.setVisible(false);
    QThread::msleep(550);
    EXPECT_EQ(faults.load(), 0U);
    item.setVisible(true);

    elapsed.restart();
    block_next_pass = true;
    item.publish(frame);
    while ((!faults.load() || block_next_pass) && elapsed.elapsed() < 3000) {
        QGuiApplication::processEvents();
        QThread::msleep(5);
    }
    ASSERT_EQ(faults.load(), 1U);
    EXPECT_STREQ(cause.load(), "render_progress_timeout");
    EXPECT_GE(fault_ms.load(), std::chrono::duration_cast<std::chrono::milliseconds>(500ms).count());
    EXPECT_LT(fault_ms.load(), std::chrono::duration_cast<std::chrono::milliseconds>(1s).count());
    item.publish(frame);
    EXPECT_EQ(rejected.load(), 1U);
    EXPECT_EQ(uploads.load(), 0U);
}

void report_render_fault(TelemetryWriter& writer, const UploadEvent& event) {
    if (event.stage == UploadEvent::Stage::fault) {
        exit_on_render_fault(writer, "restart_required", event.reason, [] {
            QMetaObject::invokeMethod(qApp, [] { QGuiApplication::exit(kRestartRequiredExit); },
                                      Qt::QueuedConnection);
        });
    }
}

TEST(UploadPixels, PermanentPreDrawStallExitsProcess) {
    if (qEnvironmentVariableIsSet("AA_TEST_PERMANENT_RENDER_STALL")) {
        TelemetryWriter writer;
        QQuickWindow window;
        window.setGeometry(0, 0, 4, 4);
        VideoItem item(window.contentItem());
        item.setSize(QSizeF(4, 4));
        item.enable_upload([&](const UploadEvent& event) { report_render_fault(writer, event); });
        window.show();
        QElapsedTimer timeout;
        timeout.start();
        while (!window.isExposed() && timeout.elapsed() < 2000) {
            QGuiApplication::processEvents();
            QThread::msleep(5);
        }
        ASSERT_TRUE(window.isExposed());
        QObject::connect(&window, &QQuickWindow::beforeRendering, &window, [] {
            std::puts("pre_draw_blocked");
            std::fflush(stdout);
            for (;;) { QThread::sleep(10); }
        }, Qt::DirectConnection);
        consumer::DecodedFrame frame;
        frame.upload = std::make_shared<consumer::UploadFrame>();
        item.publish(frame);
        QGuiApplication::processEvents();
        FAIL() << "the render thread did not block";
        return;
    }

    auto env = QProcessEnvironment::systemEnvironment();
    env.insert("AA_TEST_PERMANENT_RENDER_STALL", "1");
    QProcess child;
    child.setProcessEnvironment(env);
    child.start(QGuiApplication::applicationFilePath(),
                {"--gtest_filter=UploadPixels.PermanentPreDrawStallExitsProcess"});
    ASSERT_TRUE(child.waitForStarted());
    QByteArray output;
    QElapsedTimer startup;
    startup.start();
    while (!output.contains("pre_draw_blocked") && startup.elapsed() < 3000) {
        child.waitForReadyRead(100);
        output += child.readAllStandardOutput();
    }
    ASSERT_TRUE(output.contains("pre_draw_blocked")) << output.constData();
    // The watchdog faults at ~500 ms and the fallback exits 750 ms later.
    // Loaded CI runners add scheduling delay, so allow headroom here; the
    // point is that a permanently wedged render thread still ends the process.
    ASSERT_TRUE(child.waitForFinished(3000));
    output += child.readAllStandardOutput();
    EXPECT_EQ(child.exitStatus(), QProcess::NormalExit);
    EXPECT_EQ(child.exitCode(), kRestartRequiredExit);
    EXPECT_EQ(output.count("\"code\":\"restart_required\",\"cause\":\"render_progress_timeout\""), 1);
}

TEST(UploadPixels, TelemetryMutexStallExitsProcess) {
    constexpr auto child_env = "AA_TEST_UPLOAD_TELEMETRY_MUTEX_STALL";
    if (qEnvironmentVariableIsSet(child_env)) {
        TelemetryWriter writer;
        std::promise<void> locked;
        auto ready = locked.get_future();
        std::thread([&] {
            const std::lock_guard lock(TelemetryWriterTestAccess::mutex(writer));
            locked.set_value();
            for (;;) { QThread::sleep(10); }
        }).detach();
        ready.wait();

        auto scene = std::make_shared<UploadScene>([&](const UploadEvent& event) {
            if (event.stage == UploadEvent::Stage::fault) {
                std::puts("render_fault");
                std::fflush(stdout);
                report_render_fault(writer, event);
            }
        });
        const UploadScene::Teardown teardown{scene};
        QThread::sleep(5);
        _exit(2); // The watchdog's exit fallback should have fired by now.
    }

    auto env = QProcessEnvironment::systemEnvironment();
    env.insert(child_env, "1");
    QProcess child;
    child.setProcessEnvironment(env);
    child.start(QGuiApplication::applicationFilePath(),
                {"--gtest_filter=UploadPixels.TelemetryMutexStallExitsProcess"});
    ASSERT_TRUE(child.waitForStarted());
    QElapsedTimer startup;
    startup.start();
    QByteArray output;
    while (!output.contains("render_fault") && child.state() != QProcess::NotRunning && startup.elapsed() < 3000) {
        child.waitForReadyRead(100);
        output += child.readAllStandardOutput();
    }
    ASSERT_TRUE(output.contains("render_fault")) << output.constData();
    ASSERT_TRUE(child.state() == QProcess::NotRunning || child.waitForFinished(1000));
    EXPECT_EQ(child.exitStatus(), QProcess::NormalExit);
    EXPECT_EQ(child.exitCode(), kRestartRequiredExit);
}

TEST(UploadPixels, CleanShutdownCancelsFaultExit) {
    constexpr auto child_env = "AA_TEST_UPLOAD_CANCEL_FAULT_EXIT";
    if (qEnvironmentVariableIsSet(child_env)) {
        TelemetryWriter writer{[](const std::string&) { return true; }};
        bool quit_requested = false;
        exit_on_render_fault(writer, "restart_required", "test_fault", [&] { quit_requested = true; });
        ASSERT_TRUE(quit_requested);
        cancel_render_fault_exit();
        QThread::sleep(1);
        return;
    }

    auto env = QProcessEnvironment::systemEnvironment();
    env.insert(child_env, "1");
    QProcess child;
    child.setProcessEnvironment(env);
    child.start(QGuiApplication::applicationFilePath(),
                {"--gtest_filter=UploadPixels.CleanShutdownCancelsFaultExit"});
    ASSERT_TRUE(child.waitForStarted());
    ASSERT_TRUE(child.waitForFinished(3000));
    EXPECT_EQ(child.exitStatus(), QProcess::NormalExit);
    EXPECT_EQ(child.exitCode(), 0) << child.readAllStandardOutput().constData();
}

// A stall injected at teardown ends the process through the restart
// fallback with `cause`. A child whose renderer faulted before the stall
// began (a watched GL call in its warm-up ran past the driver deadline on a
// slow software-GL runner) exits kFaultBeforeStallExit instead; that attempt
// says nothing about the stall, so it is retried (at most 3 attempts). The
// attempt that reaches the stall must still end with exactly `cause`.
void expect_teardown_stall_exit(const char* mode, const char* filter,
                                const char* marker, const char* cause, bool slow_first_warmup = false) {
    QByteArray skipped;
    for (int attempt = 1; attempt <= 3; ++attempt) {
        auto env = QProcessEnvironment::systemEnvironment();
        env.insert(teardown_case_env, mode);
        if (slow_first_warmup && attempt == 1) { env.insert(slow_warmup_env, "1"); }
        QProcess child;
        child.setProcessEnvironment(env);
        child.start(QGuiApplication::applicationFilePath(), {filter});
        ASSERT_TRUE(child.waitForStarted());
        QElapsedTimer timeout;
        timeout.start();
        QByteArray output;
        while (!output.contains(marker) && child.state() != QProcess::NotRunning && timeout.elapsed() < 3000) {
            child.waitForReadyRead(100);
            output += child.readAllStandardOutput();
        }
        if (!output.contains(marker) && child.state() == QProcess::NotRunning &&
            child.exitStatus() == QProcess::NormalExit && child.exitCode() == kFaultBeforeStallExit) {
            output += child.readAllStandardOutput();
            // Only a warm-up driver timeout is an environmental early fault.
            ASSERT_TRUE(output.contains("fault_before_stall opengl_driver_timeout")) << output.constData();
            skipped += "attempt " + QByteArray::number(attempt) + ": " + output;
            continue;
        }
        if (slow_first_warmup) {
            // The injection must have produced the early fault on attempt 1.
            EXPECT_TRUE(skipped.startsWith("attempt 1: ") &&
                        skipped.contains("fault_before_stall opengl_driver_timeout")) << skipped.constData();
        }
        ASSERT_TRUE(output.contains(marker)) << skipped.constData() << output.constData()
                                             << child.readAllStandardError().constData();
        ASSERT_TRUE(child.state() == QProcess::NotRunning || child.waitForFinished(3000));
        output += child.readAllStandardOutput();
        EXPECT_EQ(child.exitStatus(), QProcess::NormalExit);
        EXPECT_EQ(child.exitCode(), kRestartRequiredExit);
        EXPECT_EQ(output.count(QByteArray("\"code\":\"restart_required\",\"cause\":\"") + cause + "\""), 1)
            << output.constData();
        if (!skipped.isEmpty()) { std::printf("retried after a fault before the stall:\n%s", skipped.constData()); }
        return;
    }
    FAIL() << "every attempt faulted before the stall:\n" << skipped.constData();
}

class DetachWindow final : public QQuickWindow {
public:
    ~DetachWindow() override {
        if (qEnvironmentVariable(teardown_case_env) == "detach") { block_teardown("idle_detach_blocked"); }
    }
};

TEST(UploadPixels, IdleNativeDetachStallExitsProcess) {
    if (qEnvironmentVariable(teardown_case_env) != "detach") {
        expect_teardown_stall_exit("detach", "--gtest_filter=UploadPixels.IdleNativeDetachStallExitsProcess",
                                  "idle_detach_blocked", "teardown_progress_timeout");
        return;
    }

    TelemetryWriter writer;
    auto* window = new DetachWindow;
    auto* item = new VideoItem(window->contentItem());
    item->enable_upload([&](const UploadEvent& event) { report_render_fault(writer, event); });
    auto* container = QWidget::createWindowContainer(window);
    // No frame was ever published and deletion stalls before scene invalidation.
    const auto teardown = item->begin_upload_teardown();
    item->clear_upload();
    delete container;
    FAIL() << "the native detach did not block";
}

TEST(UploadPixels, ShaderDestructionStallExitsProcess) {
    if (qEnvironmentVariable(teardown_case_env) != "shader") {
        expect_teardown_stall_exit("shader", "--gtest_filter=UploadPixels.ShaderDestructionStallExitsProcess",
                                  "shader_destruction_blocked", "opengl_driver_timeout");
        return;
    }

    TelemetryWriter writer;
    auto window = std::make_unique<QQuickWindow>();
    window->setGeometry(0, 0, 4, 4);
    auto* item = new VideoItem(window->contentItem());
    item->setSize(QSizeF(4, 4));
    std::atomic<bool> queued{};
    std::atomic<bool> covered{};
    item->enable_upload([&](const UploadEvent& event) {
        if (event.stage == UploadEvent::Stage::queued) { queued = true; }
        if (event.stage == UploadEvent::Stage::fence_seen) { covered = true; }
        if (event.stage == UploadEvent::Stage::fault && !stall_started) {
            std::printf("fault_before_stall %s\n", event.reason ? event.reason : "");
            std::fflush(stdout);
            _exit(kFaultBeforeStallExit);
        }
        report_render_fault(writer, event);
    });
    window->show();
    const auto wait = [](auto done) {
        QElapsedTimer timeout;
        timeout.start();
        while (!done() && timeout.elapsed() < 3000) {
            QGuiApplication::processEvents();
            QThread::msleep(5);
        }
        return done();
    };
    ASSERT_TRUE(wait([&] { return window->isExposed(); }));
    auto pixels = std::make_shared<consumer::UploadFrame>();
    pixels->planes = {{{0, 4}, {16, 2}, {20, 2}}};
    pixels->bytes.resize(24, 128);
    consumer::DecodedFrame frame;
    frame.width = 4;
    frame.height = 4;
    frame.upload = pixels;
    item->publish(frame);
    ASSERT_TRUE(wait([&] { return queued && covered; }));

    // With no frame or swap pending, scene invalidation must still watch the
    // shader delete, even when it runs outside an explicit native detach.
    qputenv(stall_shader_env, "1");
    window.reset();
    FAIL() << "the program destructor did not block";
}

TEST(UploadPixels, ShaderDestructionStallIsCheckedPastASlowWarmUp) {
    // #298 CI: a child's warm-up ran a watched GL call past the driver
    // deadline, so it ended with opengl_driver_timeout before the shader
    // stall began. Inject that on the first attempt: the test retries it and
    // still requires the stall's own cause from the attempt that reaches it.
    expect_teardown_stall_exit("shader", "--gtest_filter=UploadPixels.ShaderDestructionStallExitsProcess",
                               "shader_destruction_blocked", "opengl_driver_timeout", true);
}

TEST(UploadPixels, CleanTeardownDisarmsWatchdog) {
    std::atomic<unsigned> faults{};
    auto scene = std::make_shared<UploadScene>([&](const UploadEvent& event) {
        if (event.stage == UploadEvent::Stage::fault) { ++faults; }
    });
    {
        const UploadScene::Teardown teardown{scene};
        scene->clear();
    }
    // Keep the watchdog alive past its deadline to verify that the teardown
    // scope disarmed it even when another owner retains the scene.
    QThread::msleep(650);
    EXPECT_EQ(faults.load(), 0U);

    auto* window = new DetachWindow;
    auto* item = new VideoItem(window->contentItem());
    item->enable_upload([&](const UploadEvent& event) {
        if (event.stage == UploadEvent::Stage::fault) { ++faults; }
    });
    auto* container = QWidget::createWindowContainer(window);
    {
        const auto teardown = item->begin_upload_teardown();
        item->clear_upload();
        delete container;
    }
    EXPECT_EQ(faults.load(), 0U);
}

TEST(UploadPixels, BlockedSwapFaultsAfterGettingFenceCoverage) {
    std::atomic<unsigned> queued{0};
    std::atomic<unsigned> faults{0};
    std::atomic<const char*> reason{};
    std::atomic<qint64> fault_ms{};
    QElapsedTimer blocked;
    QQuickWindow window;
    window.setGeometry(0, 0, 4, 4);
    VideoItem item(window.contentItem());
    item.setSize(QSizeF(4, 4));
    item.enable_upload([&](const UploadEvent& event) {
        if (event.stage == UploadEvent::Stage::queued) { ++queued; }
        if (event.stage == UploadEvent::Stage::fault) {
            reason = event.reason;
            fault_ms = blocked.elapsed();
            ++faults;
        }
    });
    auto pixels = std::make_shared<consumer::UploadFrame>();
    pixels->planes = {{{0, 4}, {16, 2}, {20, 2}}};
    pixels->bytes.resize(24, 128);
    consumer::DecodedFrame frame;
    frame.width = 4;
    frame.height = 4;
    frame.upload = pixels;
    const auto wait = [](auto done) {
        QElapsedTimer timer;
        timer.start();
        while (!done() && timer.elapsed() < 3000) {
            QGuiApplication::processEvents();
            QThread::msleep(5);
        }
        return done();
    };
    window.show();
    ASSERT_TRUE(wait([&] { return window.isExposed(); }));
    item.publish(frame);
    ASSERT_TRUE(wait([&] { return queued.load() == 1; }));
    // The item's finish_pass connection is already installed. Block this
    // later afterRendering slot before the basic loop can emit frameSwapped.
    bool stall = true;
    QObject::connect(&window, &QQuickWindow::afterRendering, &window, [&] {
        if (std::exchange(stall, false)) {
            blocked.start();
            QThread::msleep(700);
        }
    }, Qt::DirectConnection);
    ++frame.frame;
    item.publish(frame);
    ASSERT_TRUE(wait([&] { return faults.load() != 0; }));
    EXPECT_EQ(faults.load(), 1U);
    EXPECT_STREQ(reason.load(), "swap_progress_timeout");
    EXPECT_LT(fault_ms.load(), 1000);
    EXPECT_EQ(queued.load(), 1U);
}

TEST(UploadPixels, VisibleUnexposedWindowDisposesFramesAndResumesOnExpose) {
    std::atomic<unsigned> queued{0};
    std::atomic<unsigned> hidden{0};
    std::atomic<unsigned> faults{0};
    QQuickWindow window;
    window.setGeometry(0, 0, 4, 4);
    VideoItem item(window.contentItem());
    item.setSize(QSizeF(4, 4));
    item.enable_upload([&](const UploadEvent& event) {
        if (event.stage == UploadEvent::Stage::queued) { ++queued; }
        if (event.stage == UploadEvent::Stage::hidden) { ++hidden; }
        if (event.stage == UploadEvent::Stage::fault) { ++faults; }
    });

    const auto wait = [](auto done) {
        QElapsedTimer timer;
        timer.start();
        while (!done() && timer.elapsed() < 3000) {
            QGuiApplication::processEvents();
            QThread::msleep(5);
        }
        return done();
    };
    auto pixels = std::make_shared<consumer::UploadFrame>();
    pixels->planes = {{{0, 4}, {16, 2}, {20, 2}}};
    pixels->bytes.resize(24, 128);
    consumer::DecodedFrame frame;
    frame.width = 4;
    frame.height = 4;
    frame.upload = pixels;

    window.show();
    ASSERT_TRUE(wait([&] { return window.isExposed(); }));
    item.publish(frame);
    ASSERT_TRUE(wait([&] { return queued.load() == 1; }));

    ++frame.frame;
    item.publish(frame);
    window.hide();
    ASSERT_TRUE(wait([&] { return !window.isExposed(); }));
    EXPECT_EQ(hidden.load(), 1U);

    window.show();
    ASSERT_TRUE(window.isVisible());
    // Hold the native expose event on the GUI thread while the producer keeps
    // publishing. A visible window can be unexposed for this entire interval.
    for (unsigned i = 0; i < 22; ++i) {
        ASSERT_FALSE(window.isExposed());
        ++frame.frame;
        item.publish(frame);
        QThread::msleep(50);
    }
    EXPECT_EQ(hidden.load(), 23U);
    EXPECT_EQ(queued.load(), 1U);
    ASSERT_EQ(faults.load(), 0U);

    ASSERT_TRUE(wait([&] { return window.isExposed(); }));
    ++frame.frame;
    item.publish(frame);
    ASSERT_TRUE(wait([&] { return queued.load() == 2; }));
    EXPECT_EQ(faults.load(), 0U);
}

TEST(UploadPixels, TransparentAncestorDisposesPendingFramesAndResumesWhenOpaque) {
    std::atomic<unsigned> queued{};
    std::atomic<unsigned> hidden{};
    std::atomic<unsigned> faults{};
    QQuickWindow window;
    window.setGeometry(0, 0, 4, 4);
    QQuickItem parent(window.contentItem());
    parent.setSize(QSizeF(4, 4));
    VideoItem item(&parent);
    item.setSize(QSizeF(4, 4));
    item.enable_upload([&](const UploadEvent& event) {
        if (event.stage == UploadEvent::Stage::queued) { ++queued; }
        if (event.stage == UploadEvent::Stage::hidden) { ++hidden; }
        if (event.stage == UploadEvent::Stage::fault) { ++faults; }
    });
    const auto wait = [](auto done) {
        QElapsedTimer timer;
        timer.start();
        while (!done() && timer.elapsed() < 3000) {
            QGuiApplication::processEvents();
            QThread::msleep(5);
        }
        return done();
    };
    auto pixels = std::make_shared<consumer::UploadFrame>();
    pixels->planes = {{{0, 4}, {16, 2}, {20, 2}}};
    pixels->bytes.resize(24, 128);
    consumer::DecodedFrame frame;
    frame.width = 4;
    frame.height = 4;
    frame.upload = pixels;

    window.show();
    ASSERT_TRUE(wait([&] { return window.isExposed(); }));
    item.publish(frame);
    ASSERT_TRUE(wait([&] { return queued.load() == 1; }));

    ++frame.frame;
    item.publish(frame);
    parent.setOpacity(0.0);
    ASSERT_TRUE(wait([&] { return hidden.load() || faults.load(); }));
    EXPECT_EQ(hidden.load(), 1U);
    ++frame.frame;
    item.publish(frame);
    EXPECT_EQ(hidden.load(), 2U);
    QThread::msleep(550);
    ASSERT_EQ(faults.load(), 0U);
    EXPECT_EQ(queued.load(), 1U);

    parent.setOpacity(1.0);
    ++frame.frame;
    item.publish(frame);
    EXPECT_TRUE(wait([&] { return queued.load() == 2; }));
    EXPECT_EQ(faults.load(), 0U);
}

TEST(UploadPixels, RendererDispositionTimesAndReplacementsArePacingOnly) {
    // #290 P2-1: a frame the renderer disposes of (here: hidden by a
    // transparent ancestor after publication) carries no disposition time
    // or replacement without pacing; with pacing it has both its token and time.
    std::mutex mutex;
    std::vector<UploadEvent> hidden;
    std::atomic<unsigned> queued{};
    std::atomic<unsigned> faults{};
    QQuickWindow window;
    window.setGeometry(0, 0, 4, 4);
    QQuickItem parent(window.contentItem());
    parent.setSize(QSizeF(4, 4));
    VideoItem item(&parent);
    item.setSize(QSizeF(4, 4));
    item.enable_upload([&](const UploadEvent& event) {
        if (event.stage == UploadEvent::Stage::queued) { ++queued; }
        if (event.stage == UploadEvent::Stage::fault) { ++faults; }
        if (event.stage == UploadEvent::Stage::hidden) {
            const std::lock_guard lock(mutex);
            hidden.push_back(event);
        }
    });
    const auto hidden_count = [&] {
        const std::lock_guard lock(mutex);
        return hidden.size();
    };
    const auto wait = [](auto done) {
        QElapsedTimer timer;
        timer.start();
        while (!done() && timer.elapsed() < 3000) {
            QGuiApplication::processEvents();
            QThread::msleep(5);
        }
        return done();
    };
    auto pixels = std::make_shared<consumer::UploadFrame>();
    pixels->planes = {{{0, 4}, {16, 2}, {20, 2}}};
    pixels->bytes.resize(24, 128);
    consumer::DecodedFrame frame;
    frame.width = 4;
    frame.height = 4;
    frame.upload = pixels;

    window.show();
    ASSERT_TRUE(wait([&] { return window.isExposed(); }));
    for (const bool pacing : {false, true}) {
        SCOPED_TRACE(pacing ? "pacing" : "no pacing");
        item.set_upload_pacing(pacing);
        parent.setOpacity(1.0);
        const auto drawn = queued.load();
        ++frame.frame;
        item.publish(frame);
        ASSERT_TRUE(wait([&] { return queued.load() == drawn + 1; }));
        const auto before = hidden_count();
        ++frame.frame;
        const auto publication = item.publish(frame);
        parent.setOpacity(0.0);
        ASSERT_TRUE(wait([&] { return hidden_count() > before || faults.load(); }));
        ASSERT_EQ(faults.load(), 0U);
        const std::lock_guard lock(mutex);
        const auto& event = hidden[before];
        EXPECT_EQ(event.frame.frame, frame.frame);
        EXPECT_EQ(event.publication, publication);
        EXPECT_EQ(event.by_publication, 0U);
        EXPECT_EQ(event.by_frame, 0U);
        if (pacing) {
            EXPECT_NE(event.publication, 0U);
            EXPECT_NE(event.observed_ns, 0U);
        } else {
            EXPECT_EQ(event.publication, 0U);
            EXPECT_EQ(event.observed_ns, 0U);
        }
    }
}

TEST(UploadPixels, SharedVideoItemDrawsPaddedPlanesWithCorrectOrientation) {
    std::atomic<std::uint64_t> queued{0};
    std::atomic<unsigned> uploads{0};
    std::atomic<bool> faulted{false};
    QQuickWindow window;
    window.setGeometry(0, 0, 4, 4);
    VideoItem item(window.contentItem());
    item.setSize(QSizeF(4, 4));
    item.enable_upload([&](const UploadEvent& event) {
        if (event.stage == UploadEvent::Stage::queued) {
            uploads = event.gl_uploads;
            ++queued;
        } else if (event.stage == UploadEvent::Stage::fault) {
            ADD_FAILURE() << event.reason;
            faulted = true;
        }
    });
    window.show();
    QElapsedTimer timeout;
    timeout.start();
    while (!window.isExposed() && timeout.elapsed() < 3000) {
        QGuiApplication::processEvents();
        QThread::msleep(5);
    }
    ASSERT_TRUE(window.isExposed());
    ASSERT_EQ(window.rendererInterface()->graphicsApi(), QSGRendererInterface::OpenGL);
    auto pixels = std::make_shared<consumer::UploadFrame>();
    pixels->matrix = consumer::YuvMatrix::bt709;
    pixels->range = consumer::YuvRange::limited;
    pixels->planes = {{{1, 7}, {31, 5}, {45, 3}}};
    pixels->bytes.resize(52, 222);
    const std::array<std::uint8_t, 4> first{16, 235, 81, 81};
    const std::array<std::uint8_t, 4> last{126, 64, 16, 235};
    for (std::size_t row = 0; row < 4; ++row) {
        const auto& values = row < 2 ? first : last;
        std::copy(values.begin(), values.end(), pixels->bytes.data() + 1 + row * 7);
    }
    pixels->bytes[31] = 128; pixels->bytes[32] = 90;
    pixels->bytes[36] = 128; pixels->bytes[37] = 128;
    pixels->bytes[45] = 128; pixels->bytes[46] = 240;
    pixels->bytes[48] = 128; pixels->bytes[49] = 128;
    consumer::DecodedFrame frame;
    frame.width = 4;
    frame.height = 4;
    frame.upload = pixels;
    item.publish(frame);
    timeout.restart();
    while (!queued.load() && !faulted.load() && timeout.elapsed() < 3000) {
        QGuiApplication::processEvents();
        QThread::msleep(5);
    }
    ASSERT_FALSE(faulted.load());
    ASSERT_EQ(queued.load(), 1U);
    EXPECT_EQ(uploads.load(), 3U);
    const auto image = window.screen()->grabWindow(window.winId()).toImage();
    ASSERT_EQ(image.size(), QSize(4, 4));
    EXPECT_EQ(image.pixel(0, 0), qRgb(0, 0, 0));
    EXPECT_EQ(image.pixel(1, 0), qRgb(255, 255, 255));
    EXPECT_EQ(image.pixel(2, 0), qRgb(255, 24, 0));
    EXPECT_EQ(image.pixel(0, 3), qRgb(128, 128, 128));
    EXPECT_EQ(image.pixel(1, 3), qRgb(56, 56, 56));
    EXPECT_EQ(image.pixel(3, 3), qRgb(255, 255, 255));
    EXPECT_EQ(queued.load(), 1U);
}

} // namespace
} // namespace aa::display::quick_video
