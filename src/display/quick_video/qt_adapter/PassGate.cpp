// SPDX-License-Identifier: GPL-3.0-or-later
#include "PassGate.hpp"

#include <QEvent>
#include <QScreen>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <utility>

namespace aa::display::quick_video {

namespace {

constexpr unsigned kMaxBlockedPasses = PassGate::kBlockedPasses * 32; // about 16 s at 60 Hz

std::chrono::nanoseconds refresh_of(const QQuickWindow& window) {
    const auto* screen = window.screen();
    const double rate = screen != nullptr ? screen->refreshRate() : 0.0;
    return std::chrono::nanoseconds{static_cast<std::int64_t>(1e9 / (rate > 1.0 ? rate : 60.0))};
}

} // namespace

struct PassGate::Pass {
    std::atomic<bool> in_flight{};
    std::atomic<std::int64_t> refresh_ns{};
    Clock::time_point rendered{}; // render thread
};

PassGate::PassGate(QQuickWindow* window, std::function<void()> opened, std::function<Clock::time_point()> now)
    : window_(window), opened_(std::move(opened)), now_(std::move(now)), pass_(std::make_shared<Pass>()) {
    pass_->refresh_ns = refresh_of(*window).count();
    window->installEventFilter(this);
    // The GUI thread is still waiting for the sync when beforeFrameBegin is
    // emitted, so once its update returns `in_flight` is up to date. A pass
    // that never begins (no size, not exposed) never closes the gate.
    begin_ = connect(window, &QQuickWindow::beforeFrameBegin, window, [pass = pass_] {
        pass->rendered = {};
        pass->in_flight = true;
    }, Qt::DirectConnection);
    rendered_ = connect(window, &QQuickWindow::afterRendering, window,
                        [now = now_, pass = pass_] { pass->rendered = now(); }, Qt::DirectConnection);
    end_ = connect(window, &QQuickWindow::afterFrameEnd, window,
                   [window, gate = QPointer<PassGate>{this}, now = now_, pass = pass_] {
        // A full queue blocks for what is left of the refresh: often not much
        // of it. A free one took 0.8 ms on the measured driver.
        const bool blocked = pass->rendered != Clock::time_point{}
            && now() - pass->rendered > std::chrono::nanoseconds{pass->refresh_ns / 8};
        pass->in_flight = false;
        // The gate can go while its window renders: only the GUI thread looks.
        QMetaObject::invokeMethod(window, [gate, blocked] {
            if (gate) { gate->pass_ended(blocked); }
        }, Qt::QueuedConnection);
    }, Qt::DirectConnection);
    drain_.setSingleShot(true);
    drain_.setTimerType(Qt::PreciseTimer);
    connect(&drain_, &QTimer::timeout, this, [this] { open(); });
}

PassGate::~PassGate() {
    disconnect(begin_);
    disconnect(rendered_);
    disconnect(end_);
}

bool PassGate::closed() const { return pass_->in_flight || drain_.isActive(); }

bool PassGate::picture() {
    if (drain_.isActive() && now_() >= drain_until_) {
        drain_.stop();
    }
    if (closed()) {
        return false;
    }
    if (std::exchange(update_owed_, false) && window_) {
        window_->requestUpdate(); // joins the caller's
    }
    return true;
}

bool PassGate::eventFilter(QObject* watched, QEvent* event) {
    if (event->type() == QEvent::UpdateRequest && watched == window_.data() && closed()) {
        update_owed_ = true;
        return true;
    }
    return QObject::eventFilter(watched, event);
}

void PassGate::pass_ended(bool blocked) {
    if (!window_ || drain_.isActive()) {
        return; // a pass Qt made on its own (an expose) says nothing about the drain
    }
    const auto refresh = refresh_of(*window_);
    pass_->refresh_ns = refresh.count();
    if (std::exchange(drained_, false)) {
        limit_ = blocked ? std::min(limit_ * 2, kMaxBlockedPasses) : kBlockedPasses;
    }
    // A pass that ends just before the refresh hardly blocks even when the
    // queue is full, so one free swap does not start the count again.
    blocked_ = blocked ? blocked_ + 1 : blocked_ - std::min(blocked_, 2U);
    // Not under a pass that began before this was delivered: its end drains
    // instead, so the next pass to end is always one that began after the drain.
    if (blocked_ >= limit_ && !pass_->in_flight) {
        blocked_ = 0;
        drained_ = true;
        drain_until_ = now_() + refresh;
        drain_.start(std::chrono::ceil<std::chrono::milliseconds>(2 * refresh));
        return;
    }
    open();
}

void PassGate::open() {
    if (closed()) {
        return; // the end of that pass, or of the drain, opens it
    }
    if (std::exchange(update_owed_, false) && window_) {
        window_->requestUpdate();
    }
    opened_();
}

} // namespace aa::display::quick_video
