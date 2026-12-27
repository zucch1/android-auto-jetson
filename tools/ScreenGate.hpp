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
    std::uint64_t set_gate(bool visible, std::uint64_t open_token,
                           std::vector<ipc::InputEvent> *delivered_releases = nullptr) {
        std::lock_guard lock(mutex_);
        const std::uint64_t next_token = visible ? open_token : 0ULL;
        if (!visible || next_token != gate_.open_token) {
            ++gate_.epoch;
        }
        gate_.visible = visible;
        gate_.open_token = next_token;
        if (delivered_releases != nullptr) {
            if (delivered_touch_held_) {
                delivered_releases->push_back(
                    ipc::TouchEvent{delivered_touch_x_, delivered_touch_y_, ipc::TouchAction::up});
            }
            for (const auto keycode : delivered_keys_) {
                delivered_releases->push_back(ipc::KeyEvent{keycode, false});
            }
        }
        dropped_ += queue_.size();
        clear_queue_and_held_locked();
        return dropped_;
    }
    std::uint64_t set_visible(bool visible,
                              std::vector<ipc::InputEvent> *delivered_releases = nullptr) {
        return set_gate(visible, 0, delivered_releases);
    }
    // New link on the same screen gate: drop queued events and held state from
    // the retired link while keeping gate visibility, epoch, and open token.
    void reset_link() {
        std::lock_guard lock(mutex_);
        dropped_ += queue_.size();
        const bool touch_held = touch_held_;
        auto held_keys = held_keys_;
        clear_queue_and_held_locked();
        // The new link never got these presses: drop the rest of each gesture.
        touch_suppressed_ = touch_held;
        suppressed_keys_ = std::move(held_keys);
    }
    void count_drop() {
        std::lock_guard lock(mutex_);
        ++dropped_;
    }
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
    // Queue synthetic releases for anything still held when the input sender
    // disconnects while the gate is open.
    void release_held() {
        std::lock_guard lock(mutex_);
        release_held_locked(gate_.visible);
    }
    void release_held_for_epoch(std::uint64_t expected_epoch) {
        std::lock_guard lock(mutex_);
        release_held_locked(gate_.admits_bound_input() && gate_.epoch == expected_epoch);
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
        note_delivered_locked(event);
        return event;
    }

  private:
    static constexpr std::size_t kMaxQueued = 64;
    static constexpr std::size_t kMaxHeldKeys = 16;
    // Always reserve 2 non-move slots for single-pointer touch (down + up when
    // idle, or up + headroom when held) so unreleased keys cannot block touch.
    static constexpr std::size_t kTouchReserve = 2;

    [[nodiscard]] static bool is_move(const ipc::InputEvent &event) noexcept {
        const auto *touch = std::get_if<ipc::TouchEvent>(&event);
        return touch != nullptr && touch->action == ipc::TouchAction::move;
    }

    [[nodiscard]] static bool contains_key(const std::vector<std::int32_t> &keys,
                                           std::int32_t keycode) noexcept {
        return std::find(keys.begin(), keys.end(), keycode) != keys.end();
    }

    static bool erase_key(std::vector<std::int32_t> &keys, std::int32_t keycode) {
        const auto it = std::find(keys.begin(), keys.end(), keycode);
        if (it == keys.end()) {
            return false;
        }
        keys.erase(it);
        return true;
    }

    static void insert_key_bounded(std::vector<std::int32_t> &keys, std::int32_t keycode,
                                   std::size_t cap) {
        if (contains_key(keys, keycode)) {
            return;
        }
        if (keys.size() >= cap) {
            keys.erase(keys.begin());
        }
        keys.push_back(keycode);
    }

    void clear_queue_and_held_locked() {
        queue_.clear();
        non_move_queued_ = 0;
        touch_held_ = false;
        last_touch_x_ = 0;
        last_touch_y_ = 0;
        held_keys_.clear();
        touch_suppressed_ = false;
        suppressed_keys_.clear();
        delivered_touch_held_ = false;
        delivered_touch_x_ = 0;
        delivered_touch_y_ = 0;
        delivered_keys_.clear();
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

    void note_delivered_locked(const ipc::InputEvent &event) {
        if (const auto *touch = std::get_if<ipc::TouchEvent>(&event)) {
            if (touch->action == ipc::TouchAction::down) {
                delivered_touch_held_ = true;
                delivered_touch_x_ = touch->x;
                delivered_touch_y_ = touch->y;
            } else if (touch->action == ipc::TouchAction::move) {
                if (delivered_touch_held_) {
                    delivered_touch_x_ = touch->x;
                    delivered_touch_y_ = touch->y;
                }
            } else if (touch->action == ipc::TouchAction::up) {
                delivered_touch_held_ = false;
            }
            return;
        }
        if (const auto *key = std::get_if<ipc::KeyEvent>(&event)) {
            if (key->pressed) {
                insert_key_bounded(delivered_keys_, key->keycode, kMaxHeldKeys);
            } else {
                erase_key(delivered_keys_, key->keycode);
            }
        }
    }

    void release_held_locked(bool admitted) {
        if (!admitted) {
            return;
        }
        touch_suppressed_ = false;
        suppressed_keys_.clear();
        if (touch_held_) {
            push_locked(ipc::TouchEvent{last_touch_x_, last_touch_y_, ipc::TouchAction::up}, true);
        }
        while (!held_keys_.empty()) {
            const auto keycode = held_keys_.front();
            push_locked(ipc::KeyEvent{keycode, false}, true);
        }
    }

    void push_locked(const ipc::InputEvent &event, bool admitted) {
        if (!admitted) {
            ++dropped_;
            return;
        }
        if (const auto *touch = std::get_if<ipc::TouchEvent>(&event)) {
            if (touch->action == ipc::TouchAction::move) {
                if (touch_suppressed_) {
                    ++dropped_;
                    return;
                }
                if (touch_held_) {
                    last_touch_x_ = touch->x;
                    last_touch_y_ = touch->y;
                }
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

            if (touch->action == ipc::TouchAction::down) {
                touch_suppressed_ = false;
                if (non_move_queued_ + held_keys_.size() + kTouchReserve > kMaxQueued) {
                    ++dropped_;
                    if (!touch_held_) {
                        touch_suppressed_ = true;
                    }
                    return;
                }
                if (queue_.size() >= kMaxQueued && !evict_oldest_move_locked()) {
                    ++dropped_;
                    if (!touch_held_) {
                        touch_suppressed_ = true;
                    }
                    return;
                }
                queue_.push_back(event);
                ++non_move_queued_;
                touch_held_ = true;
                last_touch_x_ = touch->x;
                last_touch_y_ = touch->y;
                return;
            }

            // TouchAction::up
            if (touch_held_) {
                touch_held_ = false;
                touch_suppressed_ = false;
                if (queue_.size() >= kMaxQueued && !evict_oldest_move_locked()) {
                    ++dropped_;
                    return;
                }
                queue_.push_back(event);
                ++non_move_queued_;
                return;
            }
            if (touch_suppressed_) {
                touch_suppressed_ = false;
                ++dropped_;
                return;
            }
            if (non_move_queued_ + held_keys_.size() + 1u > kMaxQueued) {
                ++dropped_;
                return;
            }
            if (queue_.size() >= kMaxQueued && !evict_oldest_move_locked()) {
                ++dropped_;
                return;
            }
            queue_.push_back(event);
            ++non_move_queued_;
            return;
        }

        const auto *key = std::get_if<ipc::KeyEvent>(&event);
        if (key == nullptr) {
            ++dropped_;
            return;
        }
        if (key->pressed) {
            erase_key(suppressed_keys_, key->keycode);
            const bool already_held = contains_key(held_keys_, key->keycode);
            const bool evicting_oldest = !already_held && held_keys_.size() >= kMaxHeldKeys;
            // Evicting the oldest held key queues its key-up plus the new press
            // (2 queued, 0 net reserve change). A brand-new held key queues 1
            // and reserves 1 (2 total). A repeat queues 1 and reserves 0.
            const std::size_t events_to_queue = evicting_oldest ? 2u : 1u;
            const std::size_t new_reserve = (!already_held && !evicting_oldest) ? 1u : 0u;
            if (non_move_queued_ + held_keys_.size() + new_reserve + kTouchReserve +
                    events_to_queue >
                kMaxQueued) {
                ++dropped_;
                if (!already_held) {
                    insert_key_bounded(suppressed_keys_, key->keycode, kMaxQueued);
                }
                return;
            }
            while (queue_.size() + events_to_queue > kMaxQueued) {
                if (!evict_oldest_move_locked()) {
                    ++dropped_;
                    if (!already_held) {
                        insert_key_bounded(suppressed_keys_, key->keycode, kMaxQueued);
                    }
                    return;
                }
            }
            if (evicting_oldest) {
                const auto oldest = held_keys_.front();
                held_keys_.erase(held_keys_.begin());
                queue_.push_back(ipc::KeyEvent{oldest, false});
                ++non_move_queued_;
                held_keys_.push_back(key->keycode);
            } else if (!already_held) {
                held_keys_.push_back(key->keycode);
            }
            queue_.push_back(event);
            ++non_move_queued_;
            return;
        }

        // KeyEvent release (pressed == false).
        if (erase_key(held_keys_, key->keycode)) {
            if (queue_.size() >= kMaxQueued && !evict_oldest_move_locked()) {
                ++dropped_;
                return;
            }
            queue_.push_back(event);
            ++non_move_queued_;
            return;
        }
        if (erase_key(suppressed_keys_, key->keycode)) {
            ++dropped_;
            return;
        }
        if (non_move_queued_ + held_keys_.size() + kTouchReserve + 1u > kMaxQueued) {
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
    bool touch_held_{false};
    std::uint32_t last_touch_x_{};
    std::uint32_t last_touch_y_{};
    std::vector<std::int32_t> held_keys_{};
    bool touch_suppressed_{false};
    std::vector<std::int32_t> suppressed_keys_{};
    bool delivered_touch_held_{false};
    std::uint32_t delivered_touch_x_{};
    std::uint32_t delivered_touch_y_{};
    std::vector<std::int32_t> delivered_keys_{};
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
                input_queue.release_held_for_epoch(admitted.epoch);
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
        return !visible_ && !native_pending_ && pending_releases_.empty() && generation != 0 &&
               (generation % 2 == 1) && generation_ == generation;
    }
    void defer_releases(std::vector<ipc::InputEvent> releases) {
        pending_releases_.insert(pending_releases_.end(), releases.begin(), releases.end());
    }
    void clear_pending_releases() noexcept { pending_releases_.clear(); }

    template<class SetInput>
    core::Result<void> service(std::uint64_t generation, app::WiredSession& session,
                               wired_receiver::VideoOutlet& video, SetInput set_input) {
        const bool show = !generation || (generation % 2 == 0 && video.attached());
        if (!generation_ && generation == 2 && show && visible_) {
            generation_ = generation; // First explicit show on an already visible screen.
            return {};
        }
        if (generation == generation_ && show == visible_ && !native_pending_ &&
            pending_releases_.empty()) {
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
        if (!pending_releases_.empty()) {
            // Move out before sending so a re-entrant I/O checkpoint inside
            // submit_input() cannot send any release twice.
            auto releases = std::exchange(pending_releases_, {});
            for (const auto& release : releases) {
                (void)session.submit_input(release);
            }
        }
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
    std::vector<ipc::InputEvent> pending_releases_{};
};

} // namespace aa::tools
