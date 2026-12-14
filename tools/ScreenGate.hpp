// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "wired-receiver/VideoOutlet.hpp"
#include <aa/app/WiredSession.hpp>
#include <aa/ipc/InputChannel.hpp>
#include <deque>
#include <mutex>
#include <optional>
#include <utility>

namespace aa::tools {

// Accepts and immediately closes any pending connections queued in the input
// listener's kernel backlog (non-blocking), discarding any records queued on
// them. Bounded so a local connect flood cannot starve the session loop.
inline void drain_input_backlog(ipc::InputServer& server, std::size_t limit = 64) noexcept {
    for (std::size_t i = 0; i < limit; ++i) {
        auto pending = server.accept_sender(core::Milliseconds{0});
        if (!pending) {
            if (pending.error().code() == ErrorCode::timeout) break;
            continue;
        }
        pending.value().close();
    }
}

// Wired input arrives on a different thread. Changing admission and
// retiring the queue must be one operation relative to a concurrent push.
class ScreenInputQueue final {
  public:
    std::uint64_t set_visible(bool visible) {
        std::lock_guard lock(mutex_);
        visible_ = visible;
        if (!visible) ++epoch_;
        dropped_ += queue_.size();
        queue_.clear();
        return dropped_;
    }
    [[nodiscard]] bool visible() const {
        std::lock_guard lock(mutex_);
        return visible_;
    }
    [[nodiscard]] std::uint64_t epoch() const {
        std::lock_guard lock(mutex_);
        return epoch_;
    }
    void push(const ipc::InputEvent &event) {
        std::lock_guard lock(mutex_);
        if (!visible_) { ++dropped_; return; }
        if (queue_.size() < kMaxQueued) {
            queue_.push_back(event);
        }
    }
    void push_for_epoch(const ipc::InputEvent &event, std::uint64_t expected_epoch) {
        std::lock_guard lock(mutex_);
        if (!visible_ || epoch_ != expected_epoch) { ++dropped_; return; }
        if (queue_.size() < kMaxQueued) {
            queue_.push_back(event);
        }
    }
    std::optional<ipc::InputEvent> pop() {
        std::lock_guard lock(mutex_);
        if (queue_.empty()) {
            return std::nullopt;
        }
        auto event = queue_.front();
        queue_.pop_front();
        return event;
    }

  private:
    static constexpr std::size_t kMaxQueued = 64;
    mutable std::mutex mutex_{};
    bool visible_{true};
    std::uint64_t epoch_{0};
    std::uint64_t dropped_{};
    std::deque<ipc::InputEvent> queue_{};
};

// Session-thread only. Both transports service this before IDR recovery.
// Generation zero leaves legacy consumers independent of socket attachment.
class ScreenGate final {
public:
    ScreenGate() = default;
    explicit ScreenGate(bool initially_closed) noexcept
        : generation_(initially_closed ? 1 : 0),
          visible_(!initially_closed),
          native_pending_(initially_closed) {}

    [[nodiscard]] bool visible() const noexcept { return visible_; }
    [[nodiscard]] std::uint64_t generation() const noexcept { return generation_; }
    // True once the gate has locally closed AND sent native focus on the wire
    // for this exact odd close generation.
    [[nodiscard]] bool closed_at(std::uint64_t generation) const noexcept {
        return !visible_ && !native_pending_ && generation != 0 && (generation % 2 == 1) &&
               generation_ == generation;
    }

    template<class SetInput>
    core::Result<void> service(std::uint64_t generation, app::WiredSession& session,
                               wired_receiver::VideoOutlet& video, SetInput set_input) {
        const bool show = !generation || (generation % 2 == 0 && video.attached());
        if (!generation_ && generation == 2 && show && visible_) {
            generation_ = generation; // First explicit show on an already visible screen.
            return {};
        }
        if (generation == generation_ && show == visible_ && !native_pending_) {
            // The phone can stop its encoder in native focus. On a return
            // before AV START, wait until the new stream accepts IDR nudges.
            if (!idr_pending_ || !session.video_projecting() ||
                session.outbound_in_progress() || video.idr_dispatching()) return {};
            idr_pending_ = false;
            return video.request_startup_idr();
        }
        // Even if hide and show arrived in one turn, retire the old picture.
        if (visible_ && (!show || (generation && generation != generation_))) {
            visible_ = false;
            native_pending_ = true;
            idr_pending_ = false;
            set_input(false);
            video.retire_screen();
        }
        generation_ = generation;
        // A checkpoint can close locally during an AAP send. Only the owner
        // turn may write focus on the wire or reopen the gate.
        if (session.outbound_in_progress()) {
            if (native_pending_) return session.set_screen_visible(false);
            return {};
        }
        if (video.idr_dispatching()) return {};
        if (std::exchange(native_pending_, false)) {
            if (auto result = session.set_screen_visible(false); !result && !show) return result;
        }
        if (show) {
            visible_ = true;
            set_input(true);
            auto result = session.set_screen_visible(true);
            // Use normal startup recovery, including retries on a silent phone.
            if (session.video_projecting()) return video.request_startup_idr();
            idr_pending_ = visible_ && !session.has_video_start_hook();
            return result;
        }
        return {};
    }

private:
    std::uint64_t generation_{};
    bool visible_{true};
    bool native_pending_{};
    bool idr_pending_{};
};

} // namespace aa::tools
