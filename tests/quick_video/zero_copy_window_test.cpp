// SPDX-License-Identifier: GPL-3.0-or-later
// Route A's window watchdogs (docs/gpu-video.md §9) that need no GPU: the
// frame the zero-copy node renders in, up to Qt's swap, and Qt's blocking
// window teardown. Runs on the software backend; the decoder and EGL import are
// the hardware test's.
// The aa:: headers first: Qt's keyword macros would rewrite them.
#include "../../tools/dummy-display/producer_endpoint.hpp"

#include <aa/consumer/gpu/ZeroCopySession.hpp>

#include "ProjectionWidget.hpp"
#include "qt_adapter/VideoItem.hpp"

#include <aa/display/TelemetryWriter.hpp>
#include <aa/ipc/InputSocket.hpp>

#include <gtest/gtest.h>

#include <QApplication>
#include <QQuickWindow>
#include <QTimer>

#include <chrono>
#include <mutex>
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

} // namespace
} // namespace aa::display

int main(int argc, char** argv) {
    testing::InitGoogleTest(&argc, argv);
    const QApplication app(argc, argv);
    return RUN_ALL_TESTS();
}
