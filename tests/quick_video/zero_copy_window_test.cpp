// SPDX-License-Identifier: GPL-3.0-or-later
// Route A's window watchdogs (docs/gpu-video.md §9) that need no GPU: the
// frame the zero-copy node renders in, up to Qt's swap, and Qt's blocking
// window teardown. Runs on the software backend; the decoder and EGL import are
// the hardware test's.
#include "ProjectionWidget.hpp"
#include "qt_adapter/VideoItem.hpp"

#include <aa/display/TelemetryWriter.hpp>
#include <aa/ipc/InputSocket.hpp>

#include <gtest/gtest.h>

#include <QApplication>
#include <QQuickWindow>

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

} // namespace
} // namespace aa::display

int main(int argc, char** argv) {
    testing::InitGoogleTest(&argc, argv);
    const QApplication app(argc, argv);
    return RUN_ALL_TESTS();
}
