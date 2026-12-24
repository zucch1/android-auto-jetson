// SPDX-License-Identifier: GPL-3.0-or-later
// Route A's window watchdogs (docs/gpu-video.md §9) that need no GPU: the
// frame the zero-copy node renders in, up to Qt's swap, and Qt's blocking
// window teardown. Runs on the software backend; the decoder and EGL import are
// the hardware test's.
// The aa:: headers first: Qt's keyword macros would rewrite them.
#include "../../tools/dummy-display/producer_endpoint.hpp"

#include <aa/consumer/gpu/ZeroCopySession.hpp>

#include "../consumer/gpu/GpuFakes.hpp"

#include "ProjectionWidget.hpp"
#include "qt_adapter/PassGate.hpp"
#include "qt_adapter/VideoItem.hpp"

#include <aa/display/TelemetryWriter.hpp>
#include <aa/ipc/InputSocket.hpp>

#include "../../tools/dummy-display/pump_timer.hpp"

#include <gtest/gtest.h>

#include <QApplication>
#include <QQuickWindow>
#include <QThread>
#include <QTimer>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <deque>
#include <fstream>
#include <iterator>
#include <mutex>
#include <regex>
#include <string>
#include <thread>
#include <vector>

namespace aa::display {
namespace {

using namespace std::chrono_literals;

class Faults final {
public:
    void add(std::string cause) {
        const std::lock_guard lock{mutex_};
        causes_.push_back(std::move(cause));
    }
    std::vector<std::string> all() const {
        const std::lock_guard lock{mutex_};
        return causes_;
    }

private:
    mutable std::mutex mutex_;
    std::vector<std::string> causes_;
};

template<class Done>
bool events_until(Done done, std::chrono::milliseconds budget) {
    const auto deadline = std::chrono::steady_clock::now() + budget;
    while (std::chrono::steady_clock::now() < deadline) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
        if (done()) {
            return true;
        }
        std::this_thread::sleep_for(1ms);
    }
    return done();
}

// The presenter's GL side with nothing real behind it: the item's own cannot
// import on the software backend. Its imports name no image and no texture, so
// the item's releases never reach EGL with them.
class FakeGl final : public gpu_import::PresenterGl {
public:
    consumer::gpu::GraphicsContextId context() override { return 5; }
    std::optional<gpu_import::Import> import(const consumer::gpu::GpuFrame&) override { return gpu_import::Import{}; }
    bool rebind(const gpu_import::Import&) override { return true; }
    bool native_fences() override { return false; }
    std::optional<consumer::gpu::SyncFd> fence() override { return std::nullopt; }
    consumer::gpu::ContextFinishWitness finish() override {
        return consumer::gpu::ContextFinishWitness{5, live, live, live, false};
    }
    bool owns(const gpu_import::Import&) override { return true; }
    bool share_group_alive(const gpu_import::Import&) override { return true; }
    void delete_texture(const gpu_import::Import&) override {}
    bool destroy_image(const gpu_import::Import&) override { return true; }

    bool live{true};
};

// A shown zero-copy item whose presenter displays one picture of generation 9.
std::shared_ptr<consumer::gpu::CapturePool> capture_pool(std::uint64_t generation) {
    namespace gpu = consumer::gpu;
    auto entry = gpu::test::test_entry();
    entry.progress_reserve = 0;
    auto check = gpu::check_pool(*gpu::derive_layout(entry, 1920, 1088), gpu::test::test_pool(6));
    gpu::CapturePool::Dependencies dependencies;
    dependencies.backend = std::make_shared<gpu::test::FakeBackend>();
    dependencies.fences = std::make_shared<gpu::test::FakeFences>();
    return gpu::CapturePool::create(gpu::CapturePoolConfig{1, generation}, check.buffers, std::move(dependencies));
}

struct DisplayingItem {
    FakeGl gl;
    Faults faults;
    std::shared_ptr<consumer::gpu::CapturePool> pool;
    QQuickWindow window;
    quick_video::VideoItem* item{};

    void start() {
        pool = capture_pool(9);
        window.resize(320, 180);
        item = new quick_video::VideoItem(window.contentItem());
        item->setSize(QSizeF(320, 180));
        item->enable_zero_copy([](const gpu_import::PresenterEvent&) {},
                               [this](std::string_view cause) { faults.add(std::string{cause}); });
        window.show();
        ASSERT_TRUE(events_until([this] { return window.isExposed(); }, 2s));
        static_cast<void>(events_until([] { return false; }, 200ms));
        display(0);
    }
    // One drawn pass over a new picture in pool buffer `index`.
    void display(std::uint32_t index) {
        namespace gpu = consumer::gpu;
        const std::uint64_t frame = index + 1U;
        const std::uint64_t generation = pool->capture_generation();
        auto acquired =
            pool->acquire(gpu::FrameIdentity{1, generation, index, frame, frame, frame}, gpu::ResolvedColour{});
        gpu::ZeroCopyPicture picture;
        picture.frame = frame;
        picture.capture_generation = generation;
        picture.slot = std::make_shared<gpu::PictureSlot>(std::move(std::get<gpu::FrameLease>(acquired)));
        auto& presenter = item->zero_copy_scene()->presenter();
        presenter.publish(picture);
        ASSERT_TRUE(presenter.prepare(gl));
        presenter.drawn(true);
        presenter.finish_pass(gl);
    }
};

using Ticks = quick_video::ZeroCopyItemTestAccess;

void settle_events(std::chrono::milliseconds time = 50ms) {
    static_cast<void>(events_until([] { return false; }, time));
}

// A detach of what is displayed, whose render job gets no proof.
void detach_without_proof(DisplayingItem& shown) {
    auto& presenter = shown.item->zero_copy_scene()->presenter();
    shown.gl.live = false;
    presenter.detach(shown.pool->capture_generation());
    presenter.process(shown.gl);
    ASSERT_TRUE(presenter.release_pending());
}

// #305: a detach whose proof failed is tried again by the item's progress
// timer, with no new frame and no other wake.
TEST(ZeroCopyWindow, AReleaseWhoseProofFailedIsTriedAgainWithoutAFrame) {
    DisplayingItem shown;
    shown.start();
    ASSERT_FALSE(HasFatalFailure());
    detach_without_proof(shown);
    ASSERT_FALSE(HasFatalFailure());
    settle_events(); // the detach's own wake
    auto attempts = Ticks::release_attempts(*shown.item);
    EXPECT_TRUE(events_until([&] { return Ticks::release_attempts(*shown.item) >= attempts + 2; }, 2s));
    auto& presenter = shown.item->zero_copy_scene()->presenter();
    shown.gl.live = true;
    presenter.process(shown.gl);
    ASSERT_FALSE(presenter.release_pending());
    settle_events();
    attempts = Ticks::release_attempts(*shown.item);
    settle_events(350ms);
    EXPECT_EQ(Ticks::release_attempts(*shown.item), attempts);
}

// A hidden window gets one attempt per tick, and none after 1 s of ticks that
// released nothing, until something new is owed. The software backend keeps the
// node through releaseResources().
TEST(ZeroCopyWindow, AHiddenWindowGetsOneReleaseAttemptPerTickAndThenNone) {
    DisplayingItem shown;
    shown.start();
    ASSERT_FALSE(HasFatalFailure());
    Ticks::stop_progress_timer(*shown.item);
    shown.window.hide();
    ASSERT_TRUE(events_until([&] { return !shown.window.isExposed(); }, 2s));
    settle_events(); // the wakes of hiding
    auto& presenter = shown.item->zero_copy_scene()->presenter();
    ASSERT_TRUE(presenter.release_pending());
    const auto tick = [&] {
        const auto before = Ticks::release_attempts(*shown.item);
        Ticks::progress_tick(*shown.item);
        settle_events(5ms); // anything the tick queued counts against it
        return Ticks::release_attempts(*shown.item) - before;
    };
    for (int round = 0; round < 2; ++round) {
        SCOPED_TRACE(round);
        for (int i = 0; i < 10; ++i) {
            EXPECT_EQ(tick(), 1U) << i;
        }
        for (int i = 0; i < 5; ++i) {
            EXPECT_EQ(tick(), 0U) << i;
        }
        ASSERT_TRUE(presenter.release_pending());
        presenter.clear(); // a new wake: ticks try again
        settle_events();
    }
}

TEST(ZeroCopyWindow, MovingALiveSceneToAnotherWindowRequiresRestart) {
    DisplayingItem shown;
    QQuickWindow other;
    shown.start();
    ASSERT_FALSE(HasFatalFailure());
    other.resize(320, 180);
    other.show();
    ASSERT_TRUE(events_until([&] { return other.isExposed(); }, 2s));
    Ticks::stop_progress_timer(*shown.item);
    const auto scene = shown.item->zero_copy_scene();
    ASSERT_EQ(scene->nodes(&shown.window).here, 1U);
    shown.item->setParentItem(other.contentItem());
    ASSERT_EQ(shown.item->window(), &other);
    // Grab synchronizes the destination without pumping the old window's events.
    ASSERT_FALSE(other.grabWindow().isNull());
    ASSERT_EQ(scene->nodes(&other).elsewhere, 1U);
    EXPECT_EQ(scene->nodes(&other).here, 0U);
    EXPECT_EQ(shown.faults.all(), (std::vector<std::string>{"video_window_changed"}));

    detach_without_proof(shown);
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(events_until([&] { return scene->nodes(&other).elsewhere == 0; }, 2s));
    const auto attempts = Ticks::release_attempts(*shown.item);
    Ticks::progress_tick(*shown.item);
    Ticks::wake(*shown.item);
    EXPECT_EQ(Ticks::release_attempts(*shown.item), attempts);
    EXPECT_EQ(scene->nodes(&other).here, 0U);
}

// A render job still queued when the item moves must not run on the window it
// left, also while that window alone still has a node. The software backend
// runs a scheduled job at once, so the test holds the job and runs it itself.
TEST(ZeroCopyWindow, AJobQueuedBeforeAMoveDoesNothingOnTheWindowTheItemLeft) {
    for (const bool removed : {false, true}) {
        SCOPED_TRACE(removed);
        DisplayingItem shown;
        QQuickWindow other;
        shown.start();
        ASSERT_FALSE(HasFatalFailure());
        other.resize(320, 180);
        other.show();
        ASSERT_TRUE(events_until([&] { return other.isExposed(); }, 2s));
        Ticks::stop_progress_timer(*shown.item);
        const auto scene = shown.item->zero_copy_scene();
        auto passes = scene->pending_passes();
        Ticks::release_job(*shown.item)->run(); // not moved: it runs
        EXPECT_EQ(scene->pending_passes(), passes + 1);
        const auto queued = Ticks::release_job(*shown.item);
        shown.item->setParentItem(removed ? nullptr : other.contentItem());
        // No events yet: only the window left has a node.
        ASSERT_EQ(scene->nodes(&shown.window).here, 1U);
        ASSERT_EQ(scene->nodes(&shown.window).elsewhere, 0U);
        passes = scene->pending_passes();
        queued->run();
        EXPECT_EQ(scene->pending_passes(), passes);
        shown.item->setParentItem(shown.window.contentItem()); // `other` goes first
    }
}

// #305: persistence is off only to release while the window cannot render.
TEST(ZeroCopyWindow, TheSceneGraphIsPersistentAgainOnceTheWindowIsExposed) {
    for (const bool persistent : {true, false}) {
        SCOPED_TRACE(persistent);
        DisplayingItem shown;
        shown.window.setPersistentSceneGraph(persistent); // the host's choice
        shown.start();
        ASSERT_FALSE(HasFatalFailure());
        for (std::uint32_t round = 0; round < 2; ++round) {
            if (round > 0) {
                settle_events(200ms);
                shown.display(round); // the next hide has something to release
                ASSERT_FALSE(HasFatalFailure());
            }
            shown.window.hide();
            ASSERT_TRUE(events_until(
                [&shown] { return !shown.window.isExposed() && !shown.window.isPersistentSceneGraph(); }, 2s));
            shown.window.show();
            EXPECT_TRUE(events_until(
                [&] { return shown.window.isExposed() && shown.window.isPersistentSceneGraph() == persistent; }, 2s));
        }
    }
}

// An item removed from its hidden window, or destroyed, leaves the window's
// setting as it found it.
TEST(ZeroCopyWindow, AnItemRemovedOrDestroyedWhileHiddenRestoresPersistence) {
    for (const bool destroy : {false, true}) {
        SCOPED_TRACE(destroy);
        DisplayingItem shown;
        shown.start();
        ASSERT_FALSE(HasFatalFailure());
        shown.window.hide();
        ASSERT_TRUE(events_until(
            [&shown] { return !shown.window.isExposed() && !shown.window.isPersistentSceneGraph(); }, 2s));
        if (destroy) {
            delete shown.item;
        } else {
            shown.item->setParentItem(nullptr);
        }
        EXPECT_TRUE(shown.window.isPersistentSceneGraph());
        EXPECT_FALSE(shown.window.isExposed());
        if (!destroy) {
            delete shown.item;
        }
    }
}

// A frame submission that outlasts the watchdog, after every call the node
// itself makes.
TEST(ZeroCopyWindow, AFrameStuckAfterTheNodesPassIsARenderFault) {
    Faults faults;
    QQuickWindow window;
    window.resize(320, 180);
    auto* item = new quick_video::VideoItem(window.contentItem());
    item->setSize(QSizeF(320, 180));
    item->enable_zero_copy([](const gpu_import::PresenterEvent&) {},
                           [&faults](std::string_view cause) { faults.add(std::string{cause}); });
    unsigned frames = 0;
    QObject::connect(&window, &QQuickWindow::frameSwapped, &window, [&frames] { ++frames; }, Qt::DirectConnection);
    window.show();
    const auto redraw_for = [&](std::chrono::milliseconds time) {
        static_cast<void>(events_until(
            [&] {
                item->update();
                return false;
            },
            time));
    };
    redraw_for(800ms); // healthy frames are completed and stay quiet
    ASSERT_GT(frames, 0U);
    EXPECT_TRUE(faults.all().empty()) << faults.all().front();
    bool stall = true;
    QObject::connect(&window, &QQuickWindow::afterRendering, &window,
                     [&stall] {
                         if (std::exchange(stall, false)) {
                             std::this_thread::sleep_for(900ms);
                         }
                     },
                     Qt::DirectConnection);
    redraw_for(300ms);
    ASSERT_FALSE(stall);
    EXPECT_EQ(faults.all(), std::vector<std::string>{"swap_progress_timeout"});
}

// §12: the zero-copy path writes the same per-frame pacing outcomes as the
// other presenters, so a receiver release record finds its display record.
TEST(ZeroCopyWindow, EveryFrameGivenToTheWidgetHasOnePacingRecord) {
    namespace gpu = consumer::gpu;
    TelemetryWriter writer([](const std::string&) { return true; });
    ipc::InputSender input;
    auto widget = std::make_unique<qt_adapter::ProjectionWidget>(input, protocol::VideoProfile{1280, 720, 30});
    const auto path = testing::TempDir() + "display_zero_copy_pacing.jsonl";
    widget->set_pacing_log(qt_adapter::ProjectionWidget::PacingLog::open(path, PresentationPacing::json));
    widget->enable_zero_copy([&writer](std::string line) { static_cast<void>(writer.enqueue(std::move(line))); },
                             [](std::string_view, std::string_view) {});
    widget->resize(320, 180);
    widget->show();
    static_cast<void>(events_until([] { return false; }, 200ms));
    quick_video::VideoItem* item = nullptr;
    for (QWindow* each : QGuiApplication::allWindows()) {
        if (auto* window = qobject_cast<QQuickWindow*>(each)) {
            for (QQuickItem* child : window->contentItem()->childItems()) {
                item = item ? item : dynamic_cast<quick_video::VideoItem*>(child);
            }
        }
    }
    ASSERT_NE(item, nullptr);
    widget->on_video_stream(1);
    const auto pool = capture_pool(9);
    const auto give = [&](std::uint32_t index, std::uint64_t number) {
        auto acquired = pool->acquire(gpu::FrameIdentity{1, 9, index, number, number, number}, gpu::ResolvedColour{});
        auto picture = std::make_shared<gpu::ZeroCopyPicture>();
        picture->frame = number;
        picture->timestamp_ns = number * 1000;
        picture->capture_generation = 9;
        picture->slot = std::make_shared<gpu::PictureSlot>(std::move(std::get<gpu::FrameLease>(acquired)));
        consumer::DecodedFrame frame{};
        frame.frame = number;
        frame.timestamp_ns = number * 1000;
        frame.width = 1280;
        frame.height = 720;
        frame.gpu = std::move(picture);
        widget->on_frame(frame);
    };
    // No event runs in between: the item's own render cannot take a picture.
    FakeGl gl;
    auto& presenter = item->zero_copy_scene()->presenter();
    give(0, 1);
    give(1, 2); // replaces 1 in the presenter's mailbox
    ASSERT_TRUE(presenter.prepare(gl));
    presenter.drawn(true);
    presenter.finish_pass(gl);
    presenter.swapped();
    give(2, 3);
    widget->clear_video_frame(); // the stream ended with 3 pending
    widget->set_pacing_log(nullptr);
    presenter.release(gl);
    widget->stop_gpu_upload();
    widget.reset();
    std::ifstream in(path);
    const std::string text{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    const auto record = [](const char* kind, int number) {
        return std::string{"\\{\"event\":\"video_outcome\",\"kind\":\""} + kind + "\",\"frame\":" +
            std::to_string(number) + ",\"timestamp_ns\":" + std::to_string(number * 1000) + ",\"generation\":1,";
    };
    EXPECT_TRUE(std::regex_search(text, std::regex{record("superseded", 1) +
        "\"offered_ns\":[0-9]+,\"at_ns\":[0-9]+,\"by_frame\":2,\"by_timestamp_ns\":2000,"})) << text;
    EXPECT_TRUE(std::regex_search(text, std::regex{record("presented", 2)})) << text;
    EXPECT_TRUE(std::regex_search(text, std::regex{record("discarded", 3)})) << text;
    std::size_t records = 0;
    for (auto at = text.find("\"video_outcome\""); at != std::string::npos;
         at = text.find("\"video_outcome\"", at + 1)) {
        ++records;
    }
    EXPECT_EQ(records, 3U) << text;
    EXPECT_NE(text.find("{\"event\":\"pacing_log_end\",\"dropped\":0,\"io_errors\":0}\n"), std::string::npos) << text;
}

TEST(ZeroCopyWindow, ABlockedWindowTeardownIsARenderFault) {
    for (const bool blocked : {false, true}) {
        SCOPED_TRACE(blocked);
        Faults faults;
        TelemetryWriter writer([](const std::string&) { return true; });
        ipc::InputSender input;
        auto widget = std::make_unique<qt_adapter::ProjectionWidget>(input, protocol::VideoProfile{1280, 720, 30});
        widget->enable_zero_copy([&writer](std::string line) { static_cast<void>(writer.enqueue(std::move(line))); },
                                 [&faults](std::string_view, std::string_view cause) {
            faults.add(std::string{cause});
        });
        widget->resize(320, 180);
        widget->show();
        static_cast<void>(events_until([] { return false; }, 200ms));
        QQuickWindow* video = nullptr;
        for (QWindow* each : QGuiApplication::allWindows()) {
            video = video ? video : qobject_cast<QQuickWindow*>(each);
        }
        ASSERT_NE(video, nullptr);
        if (blocked) {
            // Stands in for Qt waiting on a render thread stuck in endFrame().
            QObject::connect(video, &QObject::destroyed, [] { std::this_thread::sleep_for(900ms); });
        }
        widget->stop_gpu_upload();
        EXPECT_EQ(faults.all(), blocked ? std::vector<std::string>{"teardown_progress_timeout"}
                                        : std::vector<std::string>{});
        widget.reset();
    }
}

// The shutdown main.cpp runs on the zero-copy path, with its handler and
// verdict: the window teardown overruns its watchdog after the event loop
// succeeded, and returns before the forced exit; also while the watchdog
// thread is still delivering the fault.
TEST(ZeroCopyWindow, ATeardownFaultThatReturnsInTimeStillEndsRestartRequired) {
    for (const std::chrono::milliseconds delivery : {0ms, 400ms}) {
        SCOPED_TRACE(delivery.count());
        render_fault_exit_cancelled.store(false);
        std::mutex mutex;
        std::vector<std::string> written;
        TelemetryWriter telemetry([&](const std::string& line) {
            const std::lock_guard lock{mutex};
            written.push_back(line);
            return true;
        });
        telemetry.set_completion_record("{\"event\":\"telemetry_complete\"}");
        const auto producers = std::make_shared<ProducerEndpoint>(telemetry);
        consumer::gpu::GpuPathState decoder; // healthy, with no owners
        ipc::InputSender input;
        auto widget = std::make_unique<qt_adapter::ProjectionWidget>(input, protocol::VideoProfile{1280, 720, 30});
        const auto handler = zero_copy_render_fault(producers, [] {
            QMetaObject::invokeMethod(qApp, [] { QApplication::exit(kRestartRequiredExit); }, Qt::QueuedConnection);
        });
        widget->enable_zero_copy([producers](std::string line) { producers->enqueue(std::move(line)); },
                                 [handler, delivery](std::string_view code, std::string_view cause) {
                                     std::this_thread::sleep_for(delivery);
                                     handler(code, cause);
                                 });
        // As main.cpp's decode sessions do, this keeps the scene past the
        // window's teardown.
        const auto detach = widget->zero_copy_detach();
        ASSERT_TRUE(detach);
        widget->resize(320, 180);
        widget->show();
        QTimer::singleShot(200, qApp, [] { QApplication::exit(0); });
        int outcome = QApplication::exec();
        ASSERT_EQ(outcome, 0);
        QQuickWindow* video = nullptr;
        for (QWindow* each : QGuiApplication::allWindows()) {
            video = video ? video : qobject_cast<QQuickWindow*>(each);
        }
        ASSERT_NE(video, nullptr);
        // Past the 500 ms watchdog, inside the 750 ms the fallback then allows.
        QObject::connect(video, &QObject::destroyed, [] { std::this_thread::sleep_for(650ms); });
        widget->stop_gpu_upload();
        cancel_render_fault_exit();
        outcome = zero_copy_verdict(outcome, decoder, *producers, telemetry, 100ms);
        EXPECT_EQ(outcome, kRestartRequiredExit);
        EXPECT_TRUE(telemetry.close());
        widget.reset();
        // Consumes the handler's quit request, posted to a loop that had
        // returned, and outlives its cancelled 750 ms fallback before the next
        // case re-arms the flag.
        static_cast<void>(events_until([] { return false; }, 900ms));
        const std::lock_guard lock{mutex};
        std::string log;
        for (const auto& line : written) {
            log += line;
        }
        EXPECT_NE(log.find("teardown_progress_timeout"), std::string::npos) << log;
        EXPECT_NE(log.find("renderer_restart_required"), std::string::npos) << log;
        EXPECT_EQ(log.find("telemetry_complete"), std::string::npos) << log;
    }
}

// The gate alone, driven by its window's frame signals on a clock of its own.
class GatedWindow final {
public:
    static constexpr std::chrono::nanoseconds kRefresh{16'666'667};

    GatedWindow() : gate_(&window_, [this] { ++opened_; }, [this] { return now_; }) {}

    void advance(std::chrono::nanoseconds by) { now_ += by; }
    void begin() { emit window_.beforeFrameBegin(); }
    void end(bool blocked) {
        emit window_.afterRendering();
        advance(blocked ? 10ms : 1ms);
        emit window_.afterFrameEnd();
    }
    void deliver() { QCoreApplication::sendPostedEvents(&window_); }
    void pass(bool blocked) {
        begin();
        end(blocked);
        deliver();
    }
    // Blocked passes until the gate drains; 0: not within `limit`.
    unsigned passes_to_drain(unsigned limit) {
        for (unsigned count = 1; count <= limit; ++count) {
            const auto opened = opened_;
            pass(true);
            if (opened_ == opened) { return count; }
        }
        return 0;
    }
    bool picture() { return gate_.picture(); }
    [[nodiscard]] unsigned opened() const { return opened_; }

private:
    QQuickWindow window_; // never shown
    quick_video::PassGate::Clock::time_point now_{1s};
    unsigned opened_{};
    quick_video::PassGate gate_;
};

constexpr unsigned kLimit = quick_video::PassGate::kBlockedPasses;

// A drain that ends within the refresh it began in has drained nothing,
// whatever was waiting when it began.
TEST(ZeroCopyPassGate, ADrainLastsAtLeastOneRefresh) {
    GatedWindow gated;
    gated.begin();
    EXPECT_FALSE(gated.picture()); // waits for the pass, as at a full queue
    gated.end(true);
    gated.deliver();
    ASSERT_EQ(gated.passes_to_drain(kLimit), kLimit - 1);
    gated.advance(6ms);
    EXPECT_FALSE(gated.picture());
    gated.advance(GatedWindow::kRefresh - 7ms);
    EXPECT_FALSE(gated.picture());
    gated.advance(1ms);
    EXPECT_TRUE(gated.picture());
}

// With no picture the drain ends by itself.
TEST(ZeroCopyPassGate, ADrainEndsWithoutAPicture) {
    GatedWindow gated;
    ASSERT_EQ(gated.passes_to_drain(kLimit), kLimit);
    const auto opened = gated.opened();
    EXPECT_TRUE(events_until([&] { return gated.opened() == opened + 1; }, 2s));
    EXPECT_TRUE(gated.picture());
}

// Only the first pass that began after a drain shows whether it helped.
TEST(ZeroCopyPassGate, ADrainIsJudgedByThePassAfterIt) {
    for (const bool helped : {true, false}) {
        SCOPED_TRACE(helped);
        GatedWindow gated;
        for (unsigned count = 1; count < kLimit; ++count) { gated.pass(true); }
        // The next pass begins before the end of the last one is delivered.
        gated.begin();
        gated.end(true);
        gated.begin();
        gated.deliver();
        gated.end(true);
        const auto opened = gated.opened();
        gated.deliver();
        ASSERT_EQ(gated.opened(), opened); // drains
        gated.pass(true);                  // Qt's own, such as an expose
        gated.advance(GatedWindow::kRefresh);
        ASSERT_TRUE(gated.picture());
        gated.pass(!helped);
        EXPECT_EQ(gated.passes_to_drain(3 * kLimit), helped ? kLimit : 2 * kLimit - 1);
    }
}

// A 60 Hz screen behind Qt's threaded render loop (#490). A swap takes the next
// free refresh and blocks while more than `queue` are waiting for theirs.
class Screen final {
public:
    using Clock = std::chrono::steady_clock;
    static constexpr std::chrono::nanoseconds kRefresh{16'666'667};
    static constexpr std::int64_t kDriverQueue = 2; // behaves like the measured NVIDIA driver

    explicit Screen(std::int64_t queue) : queue_(queue) {}
    void fill() { filled_ = true; } // any thread: other passes take the queue

    // Render thread. Returns when the picture reaches the glass.
    Clock::time_point swap() {
        const auto now = (Clock::now() - start_) / kRefresh;
        last_ = std::max(now + 1, last_ + 1);
        if (filled_.exchange(false)) { last_ = std::max(last_, now + 1 + queue_); }
        const auto free = start_ + (last_ - queue_) * kRefresh;
        blocked_ += free > Clock::now() + kRefresh / 8 ? 1U : 0U;
        std::this_thread::sleep_until(free);
        return start_ + last_ * kRefresh;
    }

    [[nodiscard]] std::size_t blocked() const { return blocked_; }
    [[nodiscard]] Clock::time_point next_refresh() const {
        return start_ + ((Clock::now() - start_) / kRefresh + 1) * kRefresh;
    }

private:
    const std::int64_t queue_;
    const Clock::time_point start_{Clock::now()};
    std::int64_t last_{};
    std::atomic<bool> filled_{};
    std::atomic<std::size_t> blocked_{};
};

struct Playback {
    std::size_t sent{};
    std::size_t refused{};      // no free buffer
    std::size_t blocked_swaps{};
    std::uint64_t superseded{};
    std::size_t late_reads{};   // read over 8 ms after they were sent
    double read_p99_ms{};
    double glass_ms{};          // median delay to the glass over the last second
};

double percentile(std::vector<double> values, double q) {
    std::sort(values.begin(), values.end());
    return values.empty() ? 0.0 : values[static_cast<std::size_t>(static_cast<double>(values.size() - 1) * q)];
}

// Plays `length` of steady video, one picture every `interval`, through the
// display's own widget, HUD included, with the display's pump timer reading it.
// The swap queue is filled once after `fill_at` (0: never).
Playback play(std::chrono::nanoseconds interval, std::chrono::milliseconds length, std::int64_t queue,
              std::chrono::milliseconds fill_at) {
    namespace gpu = consumer::gpu;
    using Clock = Screen::Clock;
    ipc::InputSender input;
    auto widget = std::make_unique<qt_adapter::ProjectionWidget>(input, protocol::VideoProfile{1280, 720, 60});
    widget->enable_zero_copy([](std::string) {}, [](std::string_view, std::string_view cause) {
        ADD_FAILURE() << cause;
    });
    auto* window = qt_adapter::ProjectionWidgetTestAccess::upload_window(*widget);
    quick_video::VideoItem* item = nullptr;
    for (QQuickItem* child : window->contentItem()->childItems()) {
        item = item ? item : dynamic_cast<quick_video::VideoItem*>(child);
    }
    auto& presenter = item->zero_copy_scene()->presenter();
    FakeGl gl;
    Screen screen{queue};
    std::atomic<bool> threaded{};
    std::mutex mutex;
    Clock::time_point start;
    std::vector<std::pair<std::uint64_t, Clock::time_point>> shown; // picture, on the glass
    std::uint64_t drawn = 0; // render thread
    QObject::connect(window, &QQuickWindow::beforeRendering, window, [&] {
        drawn = 0;
        if (const auto draw = presenter.prepare(gl)) {
            presenter.drawn(true);
            drawn = draw->frame.identity.frame;
        }
        presenter.finish_pass(gl);
    }, Qt::DirectConnection);
    QObject::connect(window, &QQuickWindow::frameSwapped, window, [&] {
        threaded = QThread::currentThread() != qApp->thread();
        const auto glass = screen.swap();
        const std::lock_guard lock{mutex};
        if (drawn != 0) { shown.emplace_back(drawn, glass); }
    }, Qt::DirectConnection);
    widget->resize(320, 180);
    widget->show();
    static_cast<void>(events_until([] { return false; }, 200ms));

    const auto pool = capture_pool(9);
    Playback result;
    std::vector<double> reads;
    std::deque<std::pair<std::uint64_t, Clock::time_point>> decoding; // picture, decoded at
    const auto total = static_cast<std::uint64_t>(length / interval);
    std::uint64_t next = 1;
    // A fixed phase: where passes fall right on a refresh, chance decides which
    // side they land on. From here they start well inside one, also when a busy
    // machine runs them some milliseconds late.
    start = screen.next_refresh() + Screen::kRefresh - 2ms;
    const auto sent_at = [&](std::uint64_t number) { return start + static_cast<std::int64_t>(number) * interval; };
    QTimer reader;
    pump::configure(reader);
    QObject::connect(&reader, &QTimer::timeout, [&] {
        pool->poll();
        const auto now = Clock::now();
        for (; next <= total && sent_at(next) <= now; ++next) {
            reads.push_back(std::chrono::duration<double, std::milli>(now - sent_at(next)).count());
            decoding.emplace_back(next, now + 4400us); // the measured decode time
        }
        for (; !decoding.empty() && decoding.front().second <= now; decoding.pop_front()) {
            const auto number = decoding.front().first;
            std::uint32_t index = 0;
            while (index < 6 && pool->owner_of(index) != gpu::BufferOwner::decoder) { ++index; }
            if (index == 6) {
                ++result.refused;
                continue;
            }
            auto acquired =
                pool->acquire(gpu::FrameIdentity{1, 9, index, number, number, number}, gpu::ResolvedColour{});
            auto* lease = std::get_if<gpu::FrameLease>(&acquired);
            if (lease == nullptr) {
                ++result.refused;
                continue;
            }
            auto picture = std::make_shared<gpu::ZeroCopyPicture>();
            picture->frame = number;
            picture->capture_generation = 9;
            picture->slot = std::make_shared<gpu::PictureSlot>(std::move(*lease));
            consumer::DecodedFrame frame{};
            frame.frame = number;
            frame.width = 1280;
            frame.height = 720;
            frame.gpu = std::move(picture);
            widget->on_frame(frame);
        }
    });
    reader.start();
    if (fill_at > 0ms) { QTimer::singleShot(fill_at, &reader, [&screen] { screen.fill(); }); }
    static_cast<void>(events_until([&] { return next > total && decoding.empty(); }, length + 5s));
    settle_events(100ms);
    reader.stop();
    const auto scene = item->zero_copy_scene();
    widget->stop_gpu_upload(); // the render thread is gone
    widget.reset();
    std::vector<double> glass;
    for (const auto& [number, at] : shown) {
        if (sent_at(number) > sent_at(total) - 1s) {
            glass.push_back(std::chrono::duration<double, std::milli>(at - sent_at(number)).count());
        }
    }
    EXPECT_TRUE(threaded) << "needs QSG_RENDER_LOOP=threaded";
    result.sent = total;
    result.blocked_swaps = screen.blocked();
    result.superseded = scene->presenter().counters().superseded;
    result.late_reads = static_cast<std::size_t>(std::count_if(reads.begin(), reads.end(),
                                                               [](double ms) { return ms > 8.0; }));
    result.read_p99_ms = percentile(reads, 0.99);
    result.glass_ms = percentile(glass, 0.5);
    std::printf("sent %zu refused %zu blocked swaps %zu superseded %llu late reads %zu, read p99 %.1f ms, glass %.1f ms\n", result.sent,
                result.refused, result.blocked_swaps, static_cast<unsigned long long>(result.superseded), result.late_reads,
                result.read_p99_ms, result.glass_ms);
    return result;
}

struct Expected {
    std::size_t blocked_over{}; // or the run shows nothing
    std::uint64_t superseded{};
    double glass_ms{1000.0};
};

// Real time on a machine that may be busy: a run that misses is played again,
// twice at most. Without the gate every run at a full queue misses, so this
// hides no wait.
void expect_steady(std::chrono::nanoseconds interval, std::chrono::milliseconds length, std::int64_t queue,
                   std::chrono::milliseconds fill_at, const Expected& expected) {
    Playback played;
    std::size_t late = 0;
    for (int attempt = 0; attempt < 3; ++attempt) {
        played = play(interval, length, queue, fill_at);
        late = played.sent / 20;
        if (played.blocked_swaps > expected.blocked_over && played.refused == 0 && played.late_reads <= late
            && played.superseded <= expected.superseded && played.glass_ms < expected.glass_ms) {
            break;
        }
    }
    EXPECT_GT(played.blocked_swaps, expected.blocked_over);
    EXPECT_EQ(played.refused, 0U);
    EXPECT_LE(played.late_reads, late);
    EXPECT_LE(played.superseded, expected.superseded);
    EXPECT_LT(played.glass_ms, expected.glass_ms);
}

// #490: the phone runs a little faster than the screen and the swap queue is
// full. The thread that reads video must not wait for the blocked swaps.
TEST(ZeroCopyPacing, BlockedSwapsDoNotDelayReadingVideo) {
    expect_steady(16'550us, 6s, Screen::kDriverQueue, 1s, {10, 7});
}

// A queue that filled once would hold every later picture back for good. Read,
// decoded and drawn takes about two refreshes; a full queue adds two.
TEST(ZeroCopyPacing, AFilledSwapQueueIsDrained) {
    expect_steady(Screen::kRefresh, 5s, Screen::kDriverQueue, 1s, {10, 5, 45.0});
}

// Where every swap waits for its refresh there is nothing to drain, and trying
// costs pictures each time: ever more rarely. (Guards the back-off only; reads
// are on time here without the gate too.)
TEST(ZeroCopyPacing, AScreenWhoseEverySwapBlocksLosesFewPictures) {
    expect_steady(Screen::kRefresh, 6s, 0, 0ms, {180, 8});
}

} // namespace
} // namespace aa::display

int main(int argc, char** argv) {
    testing::InitGoogleTest(&argc, argv);
    const QApplication app(argc, argv);
    return RUN_ALL_TESTS();
}
