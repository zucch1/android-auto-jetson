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
#include <future>
#include <thread>

namespace {

constexpr auto teardown_case_env = "AA_TEST_UPLOAD_TEARDOWN";
constexpr auto stall_shader_env = "AA_TEST_UPLOAD_STALL_SHADER_DELETE";

[[noreturn]] void block_teardown(const char* marker) {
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
namespace {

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

// #292: a fence observation whose telemetry enqueue blocks must not keep the
// watchdog from its deadline checks. The child blocks the telemetry writer,
// waits until the observation is stuck inside it, then stalls rendering; the
// render fault and the 750 ms exit fallback must still end the process.
constexpr auto blocked_observation_env = "AA_TEST_UPLOAD_BLOCKED_FENCE_OBSERVATION";

void run_blocked_fence_observation_child(const QString& path) {
    TelemetryWriter writer;
    std::promise<void> locked;
    auto writer_locked = locked.get_future();
    std::thread([&] {
        const std::lock_guard lock(TelemetryWriterTestAccess::mutex(writer));
        locked.set_value();
        for (;;) { QThread::sleep(10); }
    }).detach();
    writer_locked.wait();

    std::promise<void> entered;
    auto observation_blocked = entered.get_future();
    std::atomic<bool> observed{false};
    auto scene = std::make_shared<UploadScene>([&](const UploadEvent& event) {
        if (event.stage == UploadEvent::Stage::fence_seen) {
            if (!observed.exchange(true)) { entered.set_value(); }
            static_cast<void>(writer.enqueue("{\"event\":\"video_fence_seen\"}")); // Blocks.
        } else if (event.stage == UploadEvent::Stage::fault) {
            std::printf("render_fault:%s\n", event.reason);
            std::fflush(stdout);
            report_render_fault(writer, event);
        }
    });
    consumer::DecodedFrame frame;
    frame.upload = std::make_shared<consumer::UploadFrame>();
    UploadEvent observation{UploadEvent::Stage::fence_seen, frame};
    const auto signal = UploadSceneTestAccess::watch_pending_fence(*scene, observation);
    ASSERT_TRUE(signal);
    if (path == "watchdog") {
        signal(); // The watchdog thread itself observes the fence.
    } else {
        // Context teardown confirms the pending fence on the render thread.
        std::thread([scene] { UploadSceneTestAccess::confirm_context_finished(*scene); }).detach();
    }
    ASSERT_EQ(observation_blocked.wait_for(std::chrono::seconds(2)), std::future_status::ready);

    scene->set_visible(true);
    scene->publish(frame); // Expects a draw that never comes.
    std::puts("render_stall_started");
    std::fflush(stdout);
    QThread::sleep(5);
    _exit(2); // The watchdog's exit fallback should have fired by now.
}

void expect_blocked_fence_observation_exit(const char* path) {
    auto env = QProcessEnvironment::systemEnvironment();
    env.insert(blocked_observation_env, path);
    QProcess child;
    child.setProcessEnvironment(env);
    child.start(QGuiApplication::applicationFilePath(),
                {QString("--gtest_filter=UploadPixels.BlockedFenceObservation*")});
    ASSERT_TRUE(child.waitForStarted());
    QByteArray output;
    QElapsedTimer timer;
    timer.start();
    while (!output.contains("render_stall_started") && child.state() != QProcess::NotRunning &&
           timer.elapsed() < 3000) {
        child.waitForReadyRead(100);
        output += child.readAllStandardOutput();
    }
    ASSERT_TRUE(output.contains("render_stall_started"))
        << output.constData() << child.readAllStandardError().constData();
    timer.restart();
    // Nominal: fault at 500 ms, fallback exit 750 ms later. Allow scheduling
    // headroom like the other exit tests; before #292 the child hung here.
    ASSERT_TRUE(child.state() == QProcess::NotRunning || child.waitForFinished(3000))
        << output.constData();
    const auto exit_ms = timer.elapsed();
    output += child.readAllStandardOutput();
    EXPECT_EQ(child.exitStatus(), QProcess::NormalExit);
    EXPECT_EQ(child.exitCode(), kRestartRequiredExit) << output.constData();
    EXPECT_EQ(output.count("render_fault:render_progress_timeout"), 1) << output.constData();
    EXPECT_GE(exit_ms, 1000) << "fault or fallback fired early";
    EXPECT_LT(exit_ms, 3000);
}

TEST(UploadPixels, BlockedFenceObservationOnWatchdogStillFaultsAndExits) {
    if (qEnvironmentVariableIsSet(blocked_observation_env)) {
        run_blocked_fence_observation_child(qEnvironmentVariable(blocked_observation_env));
        return;
    }
    expect_blocked_fence_observation_exit("watchdog");
}

TEST(UploadPixels, BlockedFenceObservationOnContextFinishStillFaultsAndExits) {
    if (qEnvironmentVariableIsSet(blocked_observation_env)) {
        run_blocked_fence_observation_child(qEnvironmentVariable(blocked_observation_env));
        return;
    }
    expect_blocked_fence_observation_exit("confirm");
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

void expect_teardown_stall_exit(const char* mode, const char* filter,
                                const char* marker, const char* cause) {
    auto env = QProcessEnvironment::systemEnvironment();
    env.insert(teardown_case_env, mode);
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
    ASSERT_TRUE(output.contains(marker)) << output.constData() << child.readAllStandardError().constData();
    ASSERT_TRUE(child.state() == QProcess::NotRunning || child.waitForFinished(3000));
    output += child.readAllStandardOutput();
    EXPECT_EQ(child.exitStatus(), QProcess::NormalExit);
    EXPECT_EQ(child.exitCode(), kRestartRequiredExit);
    EXPECT_EQ(output.count(QByteArray("\"code\":\"restart_required\",\"cause\":\"") + cause + "\""), 1)
        << output.constData();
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
