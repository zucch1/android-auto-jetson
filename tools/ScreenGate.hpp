// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "wired-receiver/VideoOutlet.hpp"
#include <aa/app/WiredSession.hpp>
#include <aa/ipc/InputChannel.hpp>
#include <atomic>
#include <chrono>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

namespace aa::tools {

// Atomic snapshot of the managed screen input gate: visibility, close-epoch,
// active screen attachment generation, and open-period generation that new
// input connections must bind in their first record.
struct ScreenInputGate final {
    bool visible{true};
    std::uint64_t epoch{0};
    std::uint64_t attachment{0};
    std::uint32_t open_generation{0};

    [[nodiscard]] friend constexpr bool operator==(const ScreenInputGate&,
                                                   const ScreenInputGate&) noexcept = default;
};

// Wired input arrives on a different thread. Changing admission, advancing the
// close epoch, updating the active attachment/open generation, and retiring the
// queue must be one atomic operation relative to concurrent snapshots/pushes.
class ScreenInputQueue final {
  public:
    std::uint64_t set_gate(bool visible, std::uint64_t attachment = 0,
                           std::uint32_t open_generation = 0) {
        std::lock_guard lock(mutex_);
        const std::uint64_t next_attachment = visible ? attachment : 0ULL;
        const std::uint32_t next_open = visible ? open_generation : 0U;
        if (!visible || next_attachment != attachment_ || next_open != open_generation_) {
            ++epoch_;
        }
        visible_ = visible;
        attachment_ = next_attachment;
        open_generation_ = next_open;
        dropped_ += queue_.size();
        queue_.clear();
        return dropped_;
    }
    std::uint64_t set_visible(bool visible) {
        return set_gate(visible, 0, 0);
    }
    [[nodiscard]] ScreenInputGate snapshot() const {
        std::lock_guard lock(mutex_);
        return {visible_, epoch_, attachment_, open_generation_};
    }
    [[nodiscard]] bool visible() const {
        return snapshot().visible;
    }
    [[nodiscard]] std::uint64_t epoch() const {
        return snapshot().epoch;
    }
    void push(const ipc::InputEvent &event) {
        std::lock_guard lock(mutex_);
        if (!visible_) { ++dropped_; return; }
        if (queue_.size() < kMaxQueued) {
            queue_.push_back(event);
        }
    }
    void push_for_gate(const ipc::InputEvent &event, std::uint64_t expected_epoch,
                       std::uint64_t expected_attachment,
                       std::uint32_t expected_open_generation = 1) {
        std::lock_guard lock(mutex_);
        if (!visible_ || epoch_ != expected_epoch || attachment_ != expected_attachment ||
            open_generation_ != expected_open_generation) {
            ++dropped_;
            return;
        }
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
    std::uint64_t attachment_{0};
    std::uint32_t open_generation_{0};
    std::uint64_t dropped_{};
    std::deque<ipc::InputEvent> queue_{};
};

// One iteration of the managed wired input-thread admission loop.
// Visibility, epoch, attachment generation, and open generation are read as one
// atomic snapshot; every accepted connection must send a valid kInputKindBind
// first record matching that exact (attachment, open_generation) before any
// event is read or forwarded, and records are forwarded only while that
// (epoch, attachment, open_generation) remains open.
inline void run_managed_wired_input_iteration(
    ipc::InputServer& server, ScreenInputQueue& input_queue,
    const std::atomic<bool>& running, std::atomic<bool>& endpoint_live,
    std::atomic<std::uint64_t>& retired_epoch,
    const std::function<void()>& on_accepted = {},
    const std::function<void(const ScreenInputGate&)>& on_after_snapshot_for_test = {}) {
    const auto before = input_queue.snapshot();
    if (on_after_snapshot_for_test) {
        on_after_snapshot_for_test(before);
    }
    if (!before.visible || before.attachment == 0 || before.open_generation == 0) {
        retired_epoch.store(before.epoch, std::memory_order_release);
        std::this_thread::sleep_for(std::chrono::milliseconds{5});
        return;
    }
    auto endpoint = server.accept_sender(core::Milliseconds{20});
    if (!endpoint) {
        const auto now_gate = input_queue.snapshot();
        if (!now_gate.visible) {
            retired_epoch.store(now_gate.epoch, std::memory_order_release);
        }
        return;
    }
    const auto admitted_gate = input_queue.snapshot();
    if (!admitted_gate.visible || admitted_gate.attachment == 0 ||
        admitted_gate.open_generation == 0 || admitted_gate.epoch != before.epoch ||
        admitted_gate.attachment != before.attachment ||
        admitted_gate.open_generation != before.open_generation) {
        endpoint.value().close();
        if (!admitted_gate.visible) {
            retired_epoch.store(admitted_gate.epoch, std::memory_order_release);
        }
        return;
    }
    const auto bind_deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds{200};
    bool bound = false;
    while (running.load() && std::chrono::steady_clock::now() < bind_deadline) {
        const auto current = input_queue.snapshot();
        if (!current.visible || current.epoch != admitted_gate.epoch ||
            current.attachment != admitted_gate.attachment ||
            current.open_generation != admitted_gate.open_generation) {
            break;
        }
        auto token = endpoint.value().receive_attachment_bind(core::Milliseconds{20});
        if (!token) {
            if (token.error().code() == ErrorCode::timeout) {
                continue;
            }
            break;
        }
        const auto after_bind = input_queue.snapshot();
        if (after_bind.visible && after_bind.epoch == admitted_gate.epoch &&
            after_bind.attachment == admitted_gate.attachment &&
            after_bind.open_generation == admitted_gate.open_generation &&
            token.value().attachment_generation == admitted_gate.attachment &&
            token.value().open_generation == admitted_gate.open_generation) {
            bound = true;
        }
        break;
    }
    if (!bound) {
        endpoint.value().close();
        const auto now_gate = input_queue.snapshot();
        if (!now_gate.visible) {
            retired_epoch.store(now_gate.epoch, std::memory_order_release);
        }
        return;
    }
    endpoint_live.store(true, std::memory_order_release);
    if (on_accepted) {
        on_accepted();
    }
    while (running.load()) {
        const auto current = input_queue.snapshot();
        if (!current.visible || current.epoch != admitted_gate.epoch ||
            current.attachment != admitted_gate.attachment ||
            current.open_generation != admitted_gate.open_generation) {
            break;
        }
        auto event = endpoint.value().receive(core::Milliseconds{20});
        if (!event) {
            if (event.error().code() == ErrorCode::timeout) {
                continue;
            }
            break;
        }
        input_queue.push_for_gate(event.value(), admitted_gate.epoch, admitted_gate.attachment,
                                  admitted_gate.open_generation);
    }
    endpoint.value().close();
    endpoint_live.store(false, std::memory_order_release);
    const auto after_close = input_queue.snapshot();
    if (!after_close.visible) {
        retired_epoch.store(after_close.epoch, std::memory_order_release);
    }
}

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
