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
#include <gtest/gtest-spi.h>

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
#include <optional>
#include <vector>

namespace {

constexpr auto teardown_case_env = "AA_TEST_UPLOAD_TEARDOWN";
constexpr auto stall_shader_env = "AA_TEST_UPLOAD_STALL_SHADER_DELETE";
// Test-only: run a watched GL call past the driver deadline during warm-up,
// as a slow software-GL runner can (#298, #312).
constexpr auto slow_warmup_env = "AA_TEST_UPLOAD_SLOW_WARMUP";
constexpr auto blocked_observation_env = "AA_TEST_UPLOAD_BLOCKED_FENCE_OBSERVATION";
// Test-only: a watched call in the shader child's teardown runs past the
// driver deadline before the injected stall (a teardown regression).
constexpr auto slow_teardown_env = "AA_TEST_UPLOAD_SLOW_TEARDOWN";
// A child whose renderer faulted during its warm-up, before teardown began:
// the precondition failed, not the behaviour under test.
constexpr int kFaultBeforeStallExit = 77;
std::atomic<bool> stall_started{false};
std::atomic<bool> teardown_started{false};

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
    if (std::strcmp(name, "corner") == 0 && qEnvironmentVariableIsSet(slow_warmup_env) &&
        (qEnvironmentVariableIsSet(blocked_observation_env) ||
         (qEnvironmentVariable(teardown_case_env) == "shader" && !qEnvironmentVariableIsSet(stall_shader_env)))) {
        QThread::msleep(700); // inside initialize's watched driver call
    }
    if (qEnvironmentVariable(teardown_case_env) == "shader" && std::strcmp(name, "corner") == 0) {
        QObject::connect(this, &QObject::destroyed, qApp, [] {
            if (qEnvironmentVariableIsSet(stall_shader_env)) {
                // Past the deadline and the fallback's exit, before the stall.
                if (qEnvironmentVariableIsSet(slow_teardown_env)) { QThread::msleep(2000); }
                block_teardown("shader_destruction_blocked");
            }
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

// The child cannot use gtest assertions: a failed child exits 1, which is
// also kRestartRequiredExit.
void child_require(bool ok, const char* what) {
    if (!ok) {
        std::printf("child_check_failed:%s\n", what);
        std::fflush(stdout);
        _exit(3);
    }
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
        child_require(window.isExposed(), "exposed");
        QObject::connect(&window, &QQuickWindow::beforeRendering, &window, [] {
            std::puts("pre_draw_blocked");
            std::fflush(stdout);
            for (;;) { QThread::sleep(10); }
        }, Qt::DirectConnection);
        consumer::DecodedFrame frame;
        frame.upload = std::make_shared<consumer::UploadFrame>();
        item.publish(frame);
        QElapsedTimer pump;
        pump.start();
        while (pump.elapsed() < 2000) {
            QGuiApplication::processEvents();
            QThread::msleep(5);
        }
        child_require(false, "render_thread_did_not_block");
        return;
    }

    auto env = QProcessEnvironment::systemEnvironment();
    env.insert("AA_TEST_PERMANENT_RENDER_STALL", "1");
    QProcess child;
    child.setProcessChannelMode(QProcess::MergedChannels);
    child.setProcessEnvironment(env);
    child.start(QGuiApplication::applicationFilePath(),
                {"--gtest_filter=UploadPixels.PermanentPreDrawStallExitsProcess"});
    ASSERT_TRUE(child.waitForStarted());
    QByteArray output;
    QElapsedTimer startup;
    startup.start();
    while (!output.contains("pre_draw_blocked") && child.state() != QProcess::NotRunning && startup.elapsed() < 3000) {
        child.waitForReadyRead(100);
        output += child.readAllStandardOutput();
    }
    output += child.readAllStandardOutput();
    ASSERT_TRUE(output.contains("pre_draw_blocked"))
        << "status=" << child.exitStatus() << " code=" << child.exitCode() << "\n"
        << output.constData();
    // The watchdog faults at ~500 ms and the fallback exits 750 ms later.
    // Loaded CI runners add scheduling delay, so allow headroom here; the
    // point is that a permanently wedged render thread still ends the process.
    ASSERT_TRUE(child.state() == QProcess::NotRunning || child.waitForFinished(3000))
        << "child hung:\n" << output.constData();
    output += child.readAllStandardOutput();
    EXPECT_EQ(child.exitStatus(), QProcess::NormalExit) << output.constData();
    EXPECT_EQ(child.exitCode(), kRestartRequiredExit) << output.constData();
    EXPECT_EQ(output.count("\"code\":\"restart_required\",\"cause\":\"render_progress_timeout\""), 1)
        << output.constData();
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

// steady_clock is CLOCK_MONOTONIC here, so parent and child stamps compare.
std::uint64_t monotonic_ns() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

template<class Done>
bool wait_until(Done done) {
    QElapsedTimer timer;
    timer.start();
    while (!done()) {
        if (timer.elapsed() > 2000) { return false; }
        QThread::msleep(1);
    }
    return true;
}

consumer::DecodedFrame upload_frame(std::size_t bytes = 0) {
    consumer::DecodedFrame frame;
    auto upload = std::make_shared<consumer::UploadFrame>();
    upload->bytes.resize(bytes);
    frame.upload = std::move(upload);
    return frame;
}

// #292: fence-observation telemetry must never hold up fault detection, scene
// destruction or frame memory. The child holds its writer mutex to wedge enqueue.
void lock_writer_forever(TelemetryWriter& writer) {
    std::promise<void> locked;
    auto writer_locked = locked.get_future();
    std::thread([&] {
        const std::lock_guard lock(TelemetryWriterTestAccess::mutex(writer));
        locked.set_value();
        for (;;) { QThread::sleep(10); }
    }).detach();
    writer_locked.wait();
}

void print_render_fault(TelemetryWriter& writer, const UploadEvent& event) {
    std::printf("render_fault:%s:%llu\n", event.reason, static_cast<unsigned long long>(event.observed_ns));
    std::fflush(stdout);
    report_render_fault(writer, event);
}

void print_stall_onset(std::uint64_t started_ns = monotonic_ns()) {
    std::printf("delivery_stall_started:%llu\n", static_cast<unsigned long long>(started_ns));
    std::fflush(stdout);
}

// Bot review on #296: delivery on the real render-thread paths, after the last
// frame was drawn and swapped, with no publish afterwards. swapped() and
// release() clear every other deadline before they deliver, so only the
// delivery deadline can end a wedged consumer.
[[noreturn]] void run_real_path_delivery_child(const QString& mode) {
    TelemetryWriter writer;
    lock_writer_forever(writer);
    std::atomic<bool> stall_armed{false};
    std::atomic<bool> queued{false};
    constexpr std::uint64_t stall_frame = 42;
    auto window = std::make_unique<QQuickWindow>();
    window->setGeometry(0, 0, 4, 4);
    auto* item = new VideoItem(window->contentItem());
    item->setSize(QSizeF(4, 4));
    UploadScene* scene = nullptr;
    item->enable_upload([&](const UploadEvent& event) {
        if (event.stage == UploadEvent::Stage::queued) {
            queued = true;
        } else if (event.stage == UploadEvent::Stage::fence_seen && event.frame.frame == stall_frame) {
            print_stall_onset(UploadSceneTestAccess::delivery_started_ns(*scene));
            static_cast<void>(writer.enqueue("{\"event\":\"video_fence_seen\"}")); // Blocks.
        } else if (event.stage == UploadEvent::Stage::fault) {
            if (!stall_armed.load() && std::strcmp(event.reason, "opengl_driver_timeout") == 0) {
                std::puts("fault_before_stall opengl_driver_timeout");
                std::fflush(stdout);
                _exit(kFaultBeforeStallExit);
            }
            print_render_fault(writer, event);
        }
    });
    scene = &UploadSceneTestAccess::scene(*item);
    const auto pump_until = [](auto done) {
        QElapsedTimer timer;
        timer.start();
        while (!done() && timer.elapsed() < 3000) {
            QGuiApplication::processEvents();
            QThread::msleep(5);
        }
        return done();
    };
    window->show();
    child_require(pump_until([&] { return window->isExposed(); }), "exposed");
    auto pixels = std::make_shared<consumer::UploadFrame>();
    pixels->planes = {{{0, 4}, {16, 2}, {20, 2}}};
    pixels->bytes.resize(24, 128);
    consumer::DecodedFrame frame;
    frame.width = 4;
    frame.height = 4;
    frame.upload = pixels;
    item->publish(frame);
    child_require(pump_until([&] { return queued.load(); }), "first_frame_queued");

    // Queue one observation for the render thread; nothing else is pending.
    auto observation = upload_frame();
    observation.frame = stall_frame;
    const auto signal = UploadSceneTestAccess::watch_pending_fence(
        *scene, UploadEvent{UploadEvent::Stage::fence_seen, observation});
    child_require(static_cast<bool>(signal), "fence_queued");
    stall_armed = true;
    std::printf("delivery_stall_requested:%llu\n", static_cast<unsigned long long>(monotonic_ns()));
    std::fflush(stdout);
    signal();
    child_require(wait_until([&] { return UploadSceneTestAccess::pending_fences(*scene) == 0; }),
                  "fence_observed");
    if (mode == "swap") {
        window->update(); // A redraw: swapped() with no frame awaiting its swap.
        pump_until([] { return false; });
    } else {
        window.reset(); // Scene invalidation outside UploadScene::Teardown.
    }
    QThread::sleep(5);
    _exit(2); // The watchdog's exit fallback should have fired by now.
}

[[noreturn]] void run_blocked_fence_observation_child(const QString& mode) {
    if (mode == "swap" || mode == "release") { run_real_path_delivery_child(mode); }
    TelemetryWriter writer;
    lock_writer_forever(writer);

    std::promise<void> entered;
    auto observation_blocked = entered.get_future();
    std::atomic<bool> observed{false};
    auto scene = std::make_shared<UploadScene>([&](const UploadEvent& event) {
        if (event.stage == UploadEvent::Stage::fence_seen) {
            if (!observed.exchange(true)) { entered.set_value(); }
            static_cast<void>(writer.enqueue("{\"event\":\"video_fence_seen\"}")); // Blocks.
        } else if (event.stage == UploadEvent::Stage::fault) {
            print_render_fault(writer, event);
        }
    });
    const auto pending_fences = [&] { return UploadSceneTestAccess::pending_fences(*scene); };
    const auto observe_one = [&] {
        const auto signal = UploadSceneTestAccess::watch_pending_fence(
            *scene, UploadEvent{UploadEvent::Stage::fence_seen, upload_frame()});
        child_require(static_cast<bool>(signal), "fence_queued");
        signal();
        child_require(wait_until([&] { return pending_fences() == 0; }), "fence_observed");
    };
    // The render thread delivers observations; park it inside a blocked enqueue.
    const auto block_render_thread_in_telemetry = [&](bool confirm) {
        std::thread([scene, confirm] {
            if (confirm) { UploadSceneTestAccess::confirm_context_finished(*scene); }
            UploadSceneTestAccess::deliver_observations(*scene);
        }).detach();
        child_require(observation_blocked.wait_for(std::chrono::seconds(2)) == std::future_status::ready,
                      "observation_blocked");
    };

    if (mode == "shutdown") {
        // P2-1: an observation is waiting while telemetry is blocked; clean
        // teardown then drops the last reference. Destruction must not wait.
        observe_one();
        { const UploadScene::Teardown teardown{scene}; }
        const auto lost = scene->lost_observations();
        scene.reset();
        std::printf("scene_destroyed lost=%llu\n", static_cast<unsigned long long>(lost->load()));
        std::fflush(stdout);
        _exit(0);
    }
    if (mode == "backlog") {
        // P2-2: with telemetry blocked, covered fences must not keep frame
        // buffers alive, and observations beyond the backlog count as lost.
        observe_one();
        block_render_thread_in_telemetry(false);
        std::vector<std::weak_ptr<const consumer::UploadFrame>> buffers;
        for (int round = 0; round < 2; ++round) {
            std::vector<std::function<void()>> fence_signals;
            for (int i = 0; i < 32; ++i) {
                const auto frame = upload_frame(64 * 1024);
                buffers.push_back(frame.upload);
                fence_signals.push_back(UploadSceneTestAccess::watch_pending_fence(
                    *scene, UploadEvent{UploadEvent::Stage::fence_seen, frame}));
                child_require(static_cast<bool>(fence_signals.back()), "backlog_fence_queued");
            }
            for (const auto& signal : fence_signals) { signal(); }
            child_require(wait_until([&] { return pending_fences() == 0; }), "backlog_observed");
        }
        const auto alive = std::count_if(buffers.begin(), buffers.end(),
                                         [](const auto& buffer) { return !buffer.expired(); });
        std::printf("backlog buffers_alive=%td lost=%llu\n", alive,
                    static_cast<unsigned long long>(scene->lost_observations()->load()));
        std::fflush(stdout);
        _exit(0);
    }

    // Delivery wedges with no frame pending and no later publish: an
    // observation from the watchdog thread (fence signalled) or from context
    // release (confirmed). Only the delivery deadline is left to fire.
    if (mode == "watchdog") {
        observe_one();
    } else {
        child_require(static_cast<bool>(UploadSceneTestAccess::watch_pending_fence(
                          *scene, UploadEvent{UploadEvent::Stage::fence_seen, upload_frame()})),
                      "fence_queued");
    }
    print_stall_onset();
    block_render_thread_in_telemetry(mode != "watchdog");
    QThread::sleep(5);
    _exit(2); // The watchdog's exit fallback should have fired by now.
}

struct ChildRun {
    QByteArray output;
    bool finished{};
    int exit_code{-1};
    QProcess::ExitStatus status{QProcess::CrashExit};
    std::uint64_t finished_ns{};
};

ChildRun run_blocked_observation_child(const char* mode, const char* test, bool slow_warmup = false) {
    auto env = QProcessEnvironment::systemEnvironment();
    env.insert(blocked_observation_env, mode);
    if (slow_warmup) { env.insert(slow_warmup_env, "1"); }
    QProcess child;
    child.setProcessEnvironment(env);
    child.start(QGuiApplication::applicationFilePath(), {QString("--gtest_filter=") + test});
    ChildRun run;
    if (!child.waitForStarted()) { return run; }
    // The parent's own bound on the whole child; timings come from the child.
    run.finished = child.waitForFinished(6000);
    run.finished_ns = monotonic_ns();
    if (!run.finished) {
        child.kill();
        child.waitForFinished(1000);
    }
    run.output = child.readAllStandardOutput() + child.readAllStandardError();
    run.exit_code = child.exitCode();
    run.status = child.exitStatus();
    return run;
}

std::uint64_t stamp_after(const QByteArray& output, const QByteArray& marker) {
    const auto at = output.indexOf(marker);
    if (at < 0) { return 0; }
    auto end = at + marker.size();
    while (end < output.size() && output[end] >= '0' && output[end] <= '9') { ++end; }
    return output.mid(at + marker.size(), end - at - marker.size()).toULongLong();
}

void expect_delivery_stall_exit(const char* mode, const char* test, bool slow_first_warmup = false) {
    using namespace std::chrono_literals;
    const auto setup_fault = [](const ChildRun& child) {
        return child.finished && child.status == QProcess::NormalExit &&
            child.exit_code == kFaultBeforeStallExit &&
            child.output.contains("fault_before_stall opengl_driver_timeout") &&
            !child.output.contains("delivery_stall_started:");
    };
    auto run = run_blocked_observation_child(mode, test, slow_first_warmup);
    if (slow_first_warmup) { ASSERT_TRUE(setup_fault(run)) << run.output.constData(); }
    QByteArray setup_faults;
    for (int attempt = 1; attempt < 3 && setup_fault(run); ++attempt) {
        setup_faults += run.output;
        run = run_blocked_observation_child(mode, test);
    }
    SCOPED_TRACE(setup_faults.constData());
    ASSERT_TRUE(run.finished) << "child hung: " << run.output.constData();
    EXPECT_EQ(run.status, QProcess::NormalExit);
    EXPECT_EQ(run.exit_code, kRestartRequiredExit) << run.output.constData();
    EXPECT_EQ(run.output.count("render_fault:"), 1) << run.output.constData();
    const auto onset = stamp_after(run.output, "delivery_stall_started:");
    const auto fault = stamp_after(run.output, "render_fault:telemetry_delivery_timeout:");
    ASSERT_NE(onset, 0U) << run.output.constData();
    ASSERT_NE(fault, 0U) << run.output.constData();
    const auto ns = [](auto duration) {
        return static_cast<std::uint64_t>(std::chrono::nanoseconds(duration).count());
    };
    if (std::strcmp(mode, "swap") == 0 || std::strcmp(mode, "release") == 0) {
        const auto requested = stamp_after(run.output, "delivery_stall_requested:");
        ASSERT_NE(requested, 0U) << run.output.constData();
        ASSERT_GE(onset, requested);
        EXPECT_LT(onset - requested, ns(2s)) << "synthetic fence delivery setup";
    }
    // Both stamps come from the child, so parent scheduling cannot move them.
    ASSERT_GE(fault, onset);
    EXPECT_GE(fault - onset, ns(500ms));
    EXPECT_LT(fault - onset, ns(1500ms));
    // The fallback exits 750 ms after the fault. The parent sees the exit no
    // earlier than it happened, so this lower bound cannot flake; the upper
    // bound leaves scheduling headroom like the other exit tests.
    EXPECT_GE(run.finished_ns - fault, ns(750ms));
    EXPECT_LT(run.finished_ns - onset, ns(3000ms));
}

TEST(UploadPixels, BlockedFenceObservationOnWatchdogStillFaultsAndExits) {
    if (qEnvironmentVariableIsSet(blocked_observation_env)) {
        run_blocked_fence_observation_child(qEnvironmentVariable(blocked_observation_env));
    }
    expect_delivery_stall_exit("watchdog", "UploadPixels.BlockedFenceObservationOnWatchdogStillFaultsAndExits");
}

TEST(UploadPixels, BlockedFenceObservationOnContextFinishStillFaultsAndExits) {
    if (qEnvironmentVariableIsSet(blocked_observation_env)) {
        run_blocked_fence_observation_child(qEnvironmentVariable(blocked_observation_env));
    }
    expect_delivery_stall_exit("confirm", "UploadPixels.BlockedFenceObservationOnContextFinishStillFaultsAndExits");
}

TEST(UploadPixels, WedgedDeliveryAfterSwapFaultsAndExits) {
    if (qEnvironmentVariableIsSet(blocked_observation_env)) {
        run_blocked_fence_observation_child(qEnvironmentVariable(blocked_observation_env));
    }
    expect_delivery_stall_exit("swap", "UploadPixels.WedgedDeliveryAfterSwapFaultsAndExits", true);
}

TEST(UploadPixels, WedgedDeliveryOnSceneInvalidationFaultsAndExits) {
    if (qEnvironmentVariableIsSet(blocked_observation_env)) {
        run_blocked_fence_observation_child(qEnvironmentVariable(blocked_observation_env));
    }
    expect_delivery_stall_exit("release", "UploadPixels.WedgedDeliveryOnSceneInvalidationFaultsAndExits");
}

TEST(UploadPixels, BlockedTelemetryDoesNotHoldSceneDestruction) {
    if (qEnvironmentVariableIsSet(blocked_observation_env)) {
        run_blocked_fence_observation_child(qEnvironmentVariable(blocked_observation_env));
    }
    const auto run = run_blocked_observation_child(
        "shutdown", "UploadPixels.BlockedTelemetryDoesNotHoldSceneDestruction");
    ASSERT_TRUE(run.finished) << "scene destruction hung: " << run.output.constData();
    EXPECT_EQ(run.status, QProcess::NormalExit);
    EXPECT_EQ(run.exit_code, 0) << run.output.constData();
    EXPECT_TRUE(run.output.contains("scene_destroyed lost=1")) << run.output.constData();
}

TEST(UploadPixels, BlockedTelemetryBacklogReleasesBuffersAndCountsLoss) {
    if (qEnvironmentVariableIsSet(blocked_observation_env)) {
        run_blocked_fence_observation_child(qEnvironmentVariable(blocked_observation_env));
    }
    const auto run = run_blocked_observation_child(
        "backlog", "UploadPixels.BlockedTelemetryBacklogReleasesBuffersAndCountsLoss");
    ASSERT_TRUE(run.finished) << "child hung: " << run.output.constData();
    EXPECT_EQ(run.exit_code, 0) << run.output.constData();
    // 64 covered while delivery is stuck on the first: 32 fit the backlog.
    EXPECT_TRUE(run.output.contains("backlog buffers_alive=0 lost=32")) << run.output.constData();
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
// fallback with `cause`. A child whose renderer faulted during its warm-up,
// before teardown began (a watched GL call ran past the driver deadline on
// a slow software-GL runner) exits kFaultBeforeStallExit instead; that
// attempt says nothing about the stall, so it is retried (at most 3
// attempts). A fault once teardown has begun is never retried. The attempt
// that reaches the stall must still end with exactly `cause`.
// first_attempt_env: a test-only injection set on attempt 1 only.
void expect_teardown_stall_exit(const char* mode, const char* filter, const char* marker, const char* cause,
                                const char* first_attempt_env = nullptr) {
    const bool slow_first_warmup = first_attempt_env == slow_warmup_env;
    QByteArray skipped;
    for (int attempt = 1; attempt <= 3; ++attempt) {
        auto env = QProcessEnvironment::systemEnvironment();
        env.insert(teardown_case_env, mode);
        if (first_attempt_env && attempt == 1) { env.insert(first_attempt_env, "1"); }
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
        if (event.stage == UploadEvent::Stage::fault && !teardown_started) {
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
    teardown_started = true; // from here on, a fault is not a warm-up fault
    window.reset();
    FAIL() << "the program destructor did not block";
}

TEST(UploadPixels, ShaderDestructionStallIsCheckedPastASlowWarmUp) {
    // #298 CI: a child's warm-up ran a watched GL call past the driver
    // deadline, so it ended with opengl_driver_timeout before the shader
    // stall began. Inject that on the first attempt: the test retries it and
    // still requires the stall's own cause from the attempt that reaches it.
    expect_teardown_stall_exit("shader", "--gtest_filter=UploadPixels.ShaderDestructionStallExitsProcess",
                               "shader_destruction_blocked", "opengl_driver_timeout", slow_warmup_env);
}

TEST(UploadPixels, ShaderTeardownTimeoutBeforeTheStallIsNotRetried) {
    // #298 bot review: a driver timeout in the real teardown (here injected
    // in the shader destructor, before the stall marker) is not a warm-up
    // fault. It must fail the check, not be retried into a later pass.
    EXPECT_FATAL_FAILURE(
        expect_teardown_stall_exit("shader", "--gtest_filter=UploadPixels.ShaderDestructionStallExitsProcess",
                                   "shader_destruction_blocked", "opengl_driver_timeout", slow_teardown_env),
        "output.contains(marker)");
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

TEST(UploadPixels, ADrawnFrameReplacedBeforeItsSwapNamesItsReplacementOnlyWhilePacing) {
    // #301: the renderer's own supersession path (retire_current) with a
    // populated replacement. A grab is a pass that draws without a swap, so
    // frame A is drawn and never queued; B then replaces it at the next pass.
    // This runs on the GUI thread (basic loop), so nothing can render between
    // the grab and B's publication: the case is deterministic.
    std::mutex mutex;
    std::vector<UploadEvent> events;
    std::atomic<unsigned> queued{};
    std::atomic<unsigned> faults{};
    QQuickWindow window;
    window.setGeometry(0, 0, 4, 4);
    VideoItem item(window.contentItem());
    item.setSize(QSizeF(4, 4));
    item.enable_upload([&](const UploadEvent& event) {
        if (event.stage == UploadEvent::Stage::queued) { ++queued; }
        if (event.stage == UploadEvent::Stage::fault) { ++faults; }
        const std::lock_guard lock(mutex);
        events.push_back(event);
    });
    const auto find = [&](UploadEvent::Stage stage, std::uint64_t frame) -> std::optional<UploadEvent> {
        const std::lock_guard lock(mutex);
        const auto it = std::find_if(events.begin(), events.end(), [&](const UploadEvent& event) {
            return event.stage == stage && event.frame.frame == frame;
        });
        if (it == events.end()) { return std::nullopt; }
        return *it;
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
    item.publish(frame);
    ASSERT_TRUE(wait([&] { return queued.load() == 1; }));
    for (const bool pacing : {false, true}) {
        SCOPED_TRACE(pacing ? "pacing" : "no pacing");
        item.set_upload_pacing(pacing);
        const auto drawn = queued.load();
        ++frame.frame;
        frame.timestamp_ns = frame.frame * 1'000'000U;
        const auto a = frame;
        const auto a_publication = item.publish(a);
        // Draws A in a pass with no swap. No events run before B is published.
        static_cast<void>(window.grabWindow());
        ASSERT_EQ(faults.load(), 0U);
        ASSERT_EQ(queued.load(), drawn) << "the grab swapped A";
        ++frame.frame;
        frame.timestamp_ns = frame.frame * 1'000'000U;
        const auto b = frame;
        const auto b_publication = item.publish(b);
        ASSERT_TRUE(wait([&] { return find(UploadEvent::Stage::queued, b.frame) || faults.load(); }));
        ASSERT_EQ(faults.load(), 0U);
        EXPECT_FALSE(find(UploadEvent::Stage::queued, a.frame));
        const auto replaced = find(UploadEvent::Stage::superseded, a.frame);
        ASSERT_TRUE(replaced);
        EXPECT_NE(replaced->drawn_ns, 0U); // drawn before it was replaced
        EXPECT_EQ(replaced->publication, a_publication);
        if (pacing) {
            ASSERT_NE(a_publication, 0U);
            ASSERT_NE(b_publication, 0U);
            EXPECT_NE(replaced->observed_ns, 0U);
            EXPECT_EQ(replaced->by_publication, b_publication);
            EXPECT_EQ(replaced->by_frame, b.frame);
            EXPECT_EQ(replaced->by_timestamp_ns, b.timestamp_ns);
        } else {
            EXPECT_EQ(replaced->publication, 0U);
            EXPECT_EQ(replaced->observed_ns, 0U);
            EXPECT_EQ(replaced->by_publication, 0U);
            EXPECT_EQ(replaced->by_frame, 0U);
            EXPECT_EQ(replaced->by_timestamp_ns, 0U);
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
