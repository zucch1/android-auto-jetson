// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "wired-receiver/VideoOutlet.hpp"
#include <aa/app/WiredSession.hpp>
#include <aa/ipc/InputChannel.hpp>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

namespace aa::tools {

// Atomic snapshot of the screen input gate. `epoch` identifies one open period
// inside this process; `open_token` is the random value the receiver published
// for it, which managed input connections must bind in their first record (0
// admits no managed input). Never log the token.
struct ScreenInputGate final {
    bool visible{true};
    std::uint64_t epoch{0};
    std::uint64_t open_token{0};

    [[nodiscard]] bool admits_bound_input() const noexcept { return visible && open_token != 0; }
    [[nodiscard]] friend constexpr bool operator==(const ScreenInputGate&,
                                                   const ScreenInputGate&) noexcept = default;
};

// Wired input arrives on a different thread. Changing admission, advancing the
// epoch, replacing the open token, and retiring the queue must be one atomic
// operation relative to concurrent snapshots/pushes.
class ScreenInputQueue final {
  public:
    std::uint64_t set_gate(bool visible, std::uint64_t open_token) {
        std::lock_guard lock(mutex_);
        const std::uint64_t next_token = visible ? open_token : 0ULL;
        if (!visible || next_token != gate_.open_token) {
            ++gate_.epoch;
        }
        gate_.visible = visible;
        gate_.open_token = next_token;
        dropped_ += queue_.size();
        queue_.clear();
        non_move_queued_ = 0;
        active_touches_ = 0;
        active_keys_.clear();
        pending_releases_ = 0;
        suppressed_touches_ = 0;
        suppressed_keys_.clear();
        return dropped_;
    }
    std::uint64_t set_visible(bool visible) { return set_gate(visible, 0); }
    [[nodiscard]] std::uint64_t dropped() const {
        std::lock_guard lock(mutex_);
        return dropped_;
    }
    [[nodiscard]] ScreenInputGate snapshot() const {
        std::lock_guard lock(mutex_);
        return gate_;
    }
    void push(const ipc::InputEvent &event) {
        std::lock_guard lock(mutex_);
        push_locked(event, gate_.visible);
    }
    // Managed input: admitted only while the period it was bound to is open.
    void push_for_epoch(const ipc::InputEvent &event, std::uint64_t expected_epoch) {
        std::lock_guard lock(mutex_);
        push_locked(event, gate_.admits_bound_input() && gate_.epoch == expected_epoch);
    }
    std::optional<ipc::InputEvent> pop() {
        std::lock_guard lock(mutex_);
        if (queue_.empty()) {
            return std::nullopt;
        }
        auto event = queue_.front();
        queue_.pop_front();
        if (!is_move(event) && non_move_queued_ > 0) {
            --non_move_queued_;
        }
        return event;
    }

  private:
    static constexpr std::size_t kMaxQueued = 64;

    [[nodiscard]] static bool is_move(const ipc::InputEvent &event) noexcept {
        const auto *touch = std::get_if<ipc::TouchEvent>(&event);
        return touch != nullptr && touch->action == ipc::TouchAction::move;
    }

    [[nodiscard]] bool evict_oldest_move_locked() {
        const auto it = std::find_if(queue_.begin(), queue_.end(), is_move);
        if (it == queue_.end()) {
            return false;
        }
        queue_.erase(it);
        ++dropped_;
        return true;
    }

    static bool decrement_key(std::vector<std::pair<std::int32_t, std::size_t>> &counts,
                              std::int32_t keycode) {
        for (auto it = counts.begin(); it != counts.end(); ++it) {
            if (it->first == keycode) {
                if (--it->second == 0) {
                    counts.erase(it);
                }
                return true;
            }
        }
        return false;
    }

    static void increment_key(std::vector<std::pair<std::int32_t, std::size_t>> &counts,
                              std::int32_t keycode, std::size_t max_entries) {
        for (auto &[code, count] : counts) {
            if (code == keycode) {
                ++count;
                return;
            }
        }
        if (counts.size() < max_entries) {
            counts.emplace_back(keycode, 1u);
        }
    }

    void push_locked(const ipc::InputEvent &event, bool admitted) {
        if (!admitted) {
            ++dropped_;
            return;
        }
        if (is_move(event)) {
            if (queue_.size() < kMaxQueued) {
                queue_.push_back(event);
                return;
            }
            if (!queue_.empty() && is_move(queue_.back())) {
                queue_.back() = event;
                ++dropped_;
                return;
            }
            if (evict_oldest_move_locked()) {
                queue_.push_back(event);
                return;
            }
            ++dropped_;
            return;
        }

        // Non-move event: touch down/up or key down/up.
        // Maintain non_move_queued_ + pending_releases_ <= kMaxQueued so every
        // accepted press reserves a slot for its eventual release.
        const auto *touch = std::get_if<ipc::TouchEvent>(&event);
        const auto *key = std::get_if<ipc::KeyEvent>(&event);
        const bool is_press = (touch != nullptr && touch->action == ipc::TouchAction::down) ||
                              (key != nullptr && key->pressed);
        if (is_press) {
            if (non_move_queued_ + pending_releases_ + 2 > kMaxQueued) {
                ++dropped_;
                if (touch != nullptr) {
                    ++suppressed_touches_;
                } else if (key != nullptr) {
                    increment_key(suppressed_keys_, key->keycode, kMaxQueued);
                }
                return;
            }
            if (queue_.size() >= kMaxQueued && !evict_oldest_move_locked()) {
                ++dropped_;
                return;
            }
            queue_.push_back(event);
            ++non_move_queued_;
            ++pending_releases_;
            if (touch != nullptr) {
                ++active_touches_;
            } else if (key != nullptr) {
                increment_key(active_keys_, key->keycode, kMaxQueued);
            }
            return;
        }

        bool matched_press = false;
        if (touch != nullptr) {
            if (active_touches_ > 0) {
                --active_touches_;
                matched_press = true;
            } else if (suppressed_touches_ > 0) {
                --suppressed_touches_;
                ++dropped_;
                return;
            }
        } else if (key != nullptr) {
            if (decrement_key(active_keys_, key->keycode)) {
                matched_press = true;
            } else if (decrement_key(suppressed_keys_, key->keycode)) {
                ++dropped_;
                return;
            }
        }

        if (matched_press) {
            --pending_releases_;
            if (queue_.size() >= kMaxQueued && !evict_oldest_move_locked()) {
                ++dropped_;
                return;
            }
            queue_.push_back(event);
            ++non_move_queued_;
            return;
        }

        if (non_move_queued_ + pending_releases_ + 1 > kMaxQueued) {
            ++dropped_;
            return;
        }
        if (queue_.size() >= kMaxQueued && !evict_oldest_move_locked()) {
            ++dropped_;
            return;
        }
        queue_.push_back(event);
        ++non_move_queued_;
    }

    mutable std::mutex mutex_{};
    ScreenInputGate gate_{};
    std::uint64_t dropped_{};
    std::deque<ipc::InputEvent> queue_{};
    std::size_t non_move_queued_{};
    std::size_t active_touches_{};
    std::vector<std::pair<std::int32_t, std::size_t>> active_keys_{};
    std::size_t pending_releases_{};
    std::size_t suppressed_touches_{};
    std::vector<std::pair<std::int32_t, std::size_t>> suppressed_keys_{};
};

// A managed input connection that does not bind within this time is closed.
inline constexpr std::chrono::milliseconds kInputBindTimeout{200};

// One iteration of the managed wired input-thread admission loop. A connection
// forwards nothing until its first record binds the open token of the snapshot
// it was accepted under, and only while that exact snapshot stays current.
inline void run_managed_wired_input_iteration(
    ipc::InputServer& server, ScreenInputQueue& input_queue,
    const std::atomic<bool>& running, std::atomic<bool>& endpoint_live,
    std::atomic<std::uint64_t>& retired_epoch,
    const std::function<void()>& on_accepted = {},
    const std::function<void(const ScreenInputGate&)>& on_after_snapshot_for_test = {},
    const std::function<std::chrono::steady_clock::time_point()>& clock_for_test = {}) {
    // With no endpoint held, a closed gate's input is retired up to its epoch.
    const auto report_retired = [&] {
        if (const auto now = input_queue.snapshot(); !now.visible) {
            retired_epoch.store(now.epoch, std::memory_order_release);
        }
    };
    const auto admitted = input_queue.snapshot();
    if (on_after_snapshot_for_test) {
        on_after_snapshot_for_test(admitted);
    }
    if (!admitted.admits_bound_input()) {
        report_retired();
        std::this_thread::sleep_for(std::chrono::milliseconds{5});
        return;
    }
    auto endpoint = server.accept_sender(core::Milliseconds{20});
    if (!endpoint) {
        report_retired();
        return;
    }
    const auto now = [&] {
        return clock_for_test ? clock_for_test() : std::chrono::steady_clock::now();
    };
    const auto current = [&] { return running.load() && input_queue.snapshot() == admitted; };
    const auto bind_deadline = now() + kInputBindTimeout;
    bool bound = false;
    while (current()) {
        const auto remaining = bind_deadline - now();
        if (remaining <= std::chrono::steady_clock::duration::zero()) {
            break;
        }
        const auto slice = std::min(
            std::chrono::milliseconds{20},
            std::chrono::duration_cast<std::chrono::milliseconds>(remaining));
        const auto token = endpoint.value().receive_open_token(
            core::Milliseconds{std::max<std::int64_t>(slice.count(), 1)});
        if (now() >= bind_deadline) {
            break;
        }
        if (!token && token.error().code() == ErrorCode::timeout) {
            continue;
        }
        bound = current() && token && token.value() == admitted.open_token;
        break;
    }
    if (bound) {
        endpoint_live.store(true, std::memory_order_release);
        if (on_accepted) {
            on_accepted();
        }
        while (current()) {
            auto event = endpoint.value().receive(core::Milliseconds{20});
            if (event) {
                input_queue.push_for_epoch(event.value(), admitted.epoch);
            } else if (event.error().code() != ErrorCode::timeout) {
                break;
            }
        }
    }
    endpoint.value().close();
    endpoint_live.store(false, std::memory_order_release);
    report_retired();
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
