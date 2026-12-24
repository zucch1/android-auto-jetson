// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QMetaObject>
#include <QObject>
#include <QPointer>
#include <QQuickWindow>
#include <QTimer>

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>

namespace aa::display::quick_video {

// Keeps the GUI thread from waiting for the screen (#490, docs/gpu-video.md
// §12). Under Qt's threaded render loop an update of a window whose render
// thread is still in the previous pass blocks the GUI thread until that pass's
// swap returns: up to a whole refresh once the swap queue is full. The gate
// holds every update of its window back while a pass is in flight and asks for
// one afterwards.
//
// A swap queue that has filled never drains at one picture per refresh, and
// every later picture is shown that much later. After about half a second of
// mostly blocked swaps the gate drains it: passes stop for at least one
// refresh, until the next picture after that, and for two at most. The newest
// picture is then drawn; the one or two it replaced are the cost.
//
// GUI thread only, except where noted.
class PassGate final : public QObject {
public:
    using Clock = std::chrono::steady_clock;

    // `opened`: a pass can be requested again. `now`: the clock, for tests; it
    // is also read on the render thread.
    PassGate(QQuickWindow* window, std::function<void()> opened,
             std::function<Clock::time_point()> now = [] { return Clock::now(); });
    ~PassGate() override;

    // A picture was handed to the renderer. Whether to request a pass now. If
    // not, `opened` follows.
    [[nodiscard]] bool picture();

    static constexpr unsigned kBlockedPasses = 30;

private:
    struct Pass; // shared with the render thread's signal handlers

    bool eventFilter(QObject* watched, QEvent* event) override;
    [[nodiscard]] bool closed() const;
    void pass_ended(bool blocked);
    void open();

    QPointer<QQuickWindow> window_;
    std::function<void()> opened_;
    const std::function<Clock::time_point()> now_;
    std::shared_ptr<Pass> pass_;
    QMetaObject::Connection begin_, rendered_, end_;
    QTimer drain_; // active while draining: its upper bound
    Clock::time_point drain_until_{}; // the first picture from here on ends it
    bool update_owed_{}; // an update of the window was held back
    unsigned blocked_{}; // up one per blocked swap, down two per free one
    // Grows while draining does not help: a screen whose every swap blocks.
    unsigned limit_{kBlockedPasses};
    bool drained_{}; // the next pass shows whether the drain helped
};

} // namespace aa::display::quick_video
