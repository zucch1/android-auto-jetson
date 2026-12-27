// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "VideoContentClock.hpp"

#include <aa/diagnostics/PacingLog.hpp>

#include <aa/ipc/IdrRecovery.hpp>
#include <aa/ipc/VideoChannel.hpp>
#include <aa/protocol/Protocol.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <memory>
#include <functional>
#include <mutex>
#include <optional>
#include <poll.h>
#include <span>
#include <string>
#include <string_view>
#include <new>
#include <thread>
#include <utility>
#include <vector>

namespace aa::wired_receiver {

inline bool is_idr_au(std::span<const std::uint8_t> payload, protocol::VideoCodec codec = protocol::VideoCodec::h264, bool* av1_reduced = nullptr) {
    // VP9 uncompressed-header syntax (WebM bitstream specification section 6.2).
    if (codec == protocol::VideoCodec::vp9) {
        std::size_t bit = 0;
        const auto read = [&](unsigned n) -> std::optional<unsigned> {
            if (bit + n > payload.size()*8) { return {}; }
            unsigned value = 0;
            while (n--) { value = (value << 1U) | ((payload[bit/8] >> (7-bit%8)) & 1U); ++bit; }
            return value;
        };
        if (read(2) != 2U) { return false; }
        const auto low = read(1), high = read(1);
        if (!low || !high) { return false; }
        if ((*low | (*high << 1U)) == 3U && !read(1)) { return false; }
        if (read(1) != 0U || read(1) != 0U || !read(2)) { return false; }
        return read(24) == 0x498342U;
    }
    // AV1 low-overhead OBU stream: bounded OBU sizes, sequence header state,
    // then show_existing_frame/frame_type (AV1 specification section 5.9.2).
    if (codec == protocol::VideoCodec::av1) {
        bool reduced = av1_reduced && *av1_reduced;
        for (std::size_t pos = 0; pos < payload.size();) {
            const auto header = payload[pos++];
            if ((header & 0x81U) != 0) { return false; }
            const auto type = (header >> 3U) & 15U;
            if (header & 4U) { if (pos == payload.size()) { return false; } ++pos; }
            std::size_t length = payload.size()-pos;
            if (header & 2U) {
                length = 0;
                bool complete = false;
                for (unsigned i = 0; i < 8 && pos < payload.size(); ++i) {
                    const auto byte = payload[pos++];
                    length |= static_cast<std::size_t>(byte & 127U) << (i*7U);
                    if (!(byte & 128U)) { complete = true; break; }
                }
                if (!complete) { return false; }
            }
            if (length > payload.size()-pos) { return false; }
            if (type == 1 && length) { reduced = (payload[pos] & 8U) != 0; if (av1_reduced) { *av1_reduced = reduced; } }
            if ((type == 3 || type == 6) && length) {
                return reduced || ((payload[pos] & 0x80U) == 0 && ((payload[pos] >> 5U) & 3U) == 0);
            }
            pos += length;
        }
        return false;
    }

    for (std::size_t index = 0; index + 4 < payload.size(); ++index) {
        if (payload[index] != 0 || payload[index + 1] != 0) {
            continue;
        }
        std::size_t nal = 0;
        if (payload[index + 2] == 1) {
            nal = index + 3;
        } else if (payload[index + 2] == 0 && payload[index + 3] == 1) {
            nal = index + 4;
        } else {
            continue;
        }
        if (nal < payload.size() && (codec == protocol::VideoCodec::h264
            ? (payload[nal] & 0x1FU) == 5U
            : ((payload[nal] >> 1U) & 0x3FU) >= 16U && ((payload[nal] >> 1U) & 0x3FU) <= 21U)) {
            return true;
        }
    }
    return false;
}

inline bool is_idr_au(const std::vector<std::uint8_t>& payload, protocol::VideoCodec codec = protocol::VideoCodec::h264, bool* av1_reduced = nullptr) {
    return is_idr_au(std::span<const std::uint8_t>{payload}, codec, av1_reduced);
}

// Whether an access unit carries a picture (VCL NAL for H.264/H.265, frame OBU
// for AV1, non-empty payload for VP9). Timed parameter-set-only units (SPS/PPS/
// VPS/AUD/SEI with no VCL NAL) produce no decoded picture and must not inflate
// the video_ingress delivery denominator (#85).
inline bool au_has_picture(std::span<const std::uint8_t> payload,
                           protocol::VideoCodec codec = protocol::VideoCodec::h264) noexcept {
    if (payload.empty()) { return false; }
    if (codec == protocol::VideoCodec::vp9) { return true; }
    if (codec == protocol::VideoCodec::av1) {
        for (std::size_t pos = 0; pos < payload.size();) {
            const auto header = payload[pos++];
            if ((header & 0x81U) != 0) { return false; }
            const auto type = (header >> 3U) & 15U;
            if (header & 4U) { if (pos == payload.size()) { return false; } ++pos; }
            std::size_t length = payload.size() - pos;
            if (header & 2U) {
                length = 0;
                bool complete = false;
                for (unsigned i = 0; i < 8 && pos < payload.size(); ++i) {
                    const auto byte = payload[pos++];
                    length |= static_cast<std::size_t>(byte & 127U) << (i * 7U);
                    if (!(byte & 128U)) { complete = true; break; }
                }
                if (!complete) { return false; }
            }
            if (length > payload.size() - pos) { return false; }
            if ((type == 3U || type == 6U) && length > 0) { return true; }
            pos += length;
        }
        return false;
    }
    const bool h264 = codec == protocol::VideoCodec::h264;
    const std::size_t header_bytes = h264 ? 1U : 2U;
    constexpr std::array<std::uint8_t, 3> prefix{0, 0, 1};
    auto start = std::search(payload.begin(), payload.end(), prefix.begin(), prefix.end());
    while (start != payload.end()) {
        const auto nal = start + 3;
        const auto next = std::search(nal, payload.end(), prefix.begin(), prefix.end());
        auto length = static_cast<std::size_t>(next - nal);
        while (length > 0 && *(nal + static_cast<std::ptrdiff_t>(length - 1)) == 0) {
            --length; // trailing zeros or the next 4-byte start code's leading 0x00
        }
        if (length >= header_bytes) {
            const unsigned type = h264 ? (*nal & 0x1FU) : ((*nal >> 1U) & 0x3FU);
            const bool vcl = h264 ? (type >= 1U && type <= 5U) : (type <= 31U);
            if (vcl) { return true; }
        }
        start = next;
    }
    return false;
}

inline bool au_has_picture(const std::vector<std::uint8_t>& payload,
                           protocol::VideoCodec codec = protocol::VideoCodec::h264) noexcept {
    return au_has_picture(std::span<const std::uint8_t>{payload}, codec);
}

// Whether a keyframe also carries what a fresh decoder needs before it: the
// parameter sets (H.264, H.265) or the sequence header (AV1). A phone's first
// keyframe of a stream does (AvSink puts the codec configuration in front); a
// later one may not. VP9 keyframes need nothing. Stops at the first picture.
inline bool carries_decoder_start(std::span<const std::uint8_t> payload, protocol::VideoCodec codec) {
    if (codec == protocol::VideoCodec::vp9) { return true; }
    if (codec == protocol::VideoCodec::av1) {
        for (std::size_t pos = 0; pos < payload.size();) {
            const auto header = payload[pos++];
            const auto type = (header >> 3U) & 15U;
            if (type == 1U) { return true; }
            if (type == 3U || type == 6U || (header & 2U) == 0) { return false; }
            if (header & 4U) { ++pos; }
            std::size_t length = 0;
            bool complete = false;
            for (unsigned i = 0; i < 8 && pos < payload.size() && !complete; ++i) {
                const auto byte = payload[pos++];
                length |= static_cast<std::size_t>(byte & 127U) << (i * 7U);
                complete = (byte & 128U) == 0;
            }
            if (!complete || length > payload.size() - pos) { return false; }
            pos += length;
        }
        return false;
    }
    bool vps = codec == protocol::VideoCodec::h264;
    bool sps = false;
    bool pps = false;
    for (std::size_t i = 0; i + 3 < payload.size(); ++i) {
        if (payload[i] != 0 || payload[i + 1] != 0 || payload[i + 2] != 1) { continue; }
        const auto byte = payload[i + 3];
        if (codec == protocol::VideoCodec::h264) {
            const auto type = byte & 0x1FU;
            if (type >= 1U && type <= 5U) { break; }
            sps = sps || type == 7U;
            pps = pps || type == 8U;
        } else {
            const auto type = (byte >> 1U) & 0x3FU;
            if (type < 32U) { break; }
            vps = vps || type == 32U;
            sps = sps || type == 33U;
            pps = pps || type == 34U;
        }
    }
    return vps && sps && pps;
}

// #85 PR 7 (docs/gpu-video.md §12): the slot a held frame was released for,
// with the AU id that crosses the video socket (the display's frame id). Opt-in
// (AA_RECEIVER_PACING_LOG); written to its own file, never to any receiver log.
struct ReleaseRecord final {
    std::uint64_t frame;        // AU id on the video socket
    std::uint64_t timestamp_ns; // wire timestamp
    std::uint64_t stream_epoch;
    std::int64_t slot_ns;       // content time + hold, steady clock
    std::int64_t arrived_ns;
    std::int64_t released_ns;
};

inline std::string release_record_json(const ReleaseRecord& r) {
    return "{\"event\":\"video_release\",\"frame\":" + std::to_string(r.frame) +
        ",\"timestamp_ns\":" + std::to_string(r.timestamp_ns) +
        ",\"stream_epoch\":" + std::to_string(r.stream_epoch) + ",\"slot_ns\":" + std::to_string(r.slot_ns) +
        ",\"arrived_ns\":" + std::to_string(r.arrived_ns) + ",\"released_ns\":" + std::to_string(r.released_ns) + "}\n";
}

using ReleaseLog = diagnostics::RecordFileLog<ReleaseRecord>;

class VideoOutlet final : public protocol::MessageSink {
public:
    using MediaLog = std::function<void(std::string_view kind, const std::string&)>;

    struct IdrRecoveryHooks final {
        std::function<bool()> projecting{};
        std::function<core::Result<void>()> request_idr{};
        std::function<std::chrono::steady_clock::time_point()> clock{};
        std::function<core::Result<void>(bool focus_transition)> request_idr_with_mode{};
        ipc::IdrRecoveryStrategy strategy{ipc::IdrRecoveryStrategy::auto_escalate};
    };

    // `log` carries lifecycle records (endpoint events, final stats). `media_log`
    // (audit L13) carries the periodic, phone-driven records (video_sent,
    // video_dropped, running decode_stats): the receiver binds it to a
    // rate-limited, never-blocking sink. Without one they go to `log` unchanged.
    explicit VideoOutlet(std::function<void(const std::string&)> log, MediaLog media_log = {},
                         bool log_peer_timing = false)
        : log_(std::move(log)), media_log_(std::move(media_log)), log_peer_timing_(log_peer_timing) {}
    ~VideoOutlet() override { close(); }

    void set_idr_recovery(IdrRecoveryHooks hooks) {
        std::lock_guard lock(mutex_);
        idr_coordinator_.set_strategy(hooks.strategy);
        idr_hooks_ = std::move(hooks);
    }

    // Runtime settings (#221, 1.11.0): a new IDR recovery strategy for the
    // running session; the next recovery step follows it.
    void set_idr_strategy(ipc::IdrRecoveryStrategy strategy) {
        std::lock_guard lock(mutex_);
        idr_coordinator_.set_strategy(strategy);
        idr_hooks_.strategy = strategy;
    }

    // Opt-in pacing evidence (#85 PR 7). Null (the default) records nothing.
    // Set before media starts.
    void set_release_log(std::shared_ptr<ReleaseLog> log) {
        std::lock_guard lock(mutex_);
        release_log_ = std::move(log);
    }

    [[nodiscard]] bool idr_dispatching() const noexcept {
        return idr_dispatching_.load(std::memory_order_acquire);
    }

    // Playout clock (wireless since 2026-11-20, wired since #228): video is held
    // this long after it arrives before it is forwarded, matching the audio
    // playout buffer so audio and video still leave the receiver together. The
    // frame keeps its arrival timestamp, so the display's video_presented
    // latency includes the delay exactly as audio_write_completed's does. Zero
    // (the arrival model, --audio-playout-ms 0) forwards at once.
    void set_presentation_delay(std::chrono::nanoseconds delay) {
        std::lock_guard lock(mutex_);
        delay_ = std::max(std::chrono::nanoseconds{0}, delay);
        delay_source_ = {};
        last_released_.reset();
    }

    // N1: the hold is read per frame from `source`, given the frame's own
    // timestamp (both receivers pass the audio playout offset
    // reported for that content time: the delay the audio it pairs with
    // really plays with), so the two stay the same quantity. The applied hold
    // never falls faster than half the time that passes, so t + hold only
    // ever rises and a frame is never pinned behind an earlier one's due
    // (no freeze, then burst; Neon P1-1). Bounded to the hold cap
    // (set_max_presentation_delay), and every capped frame is counted and logged (video_hold_capped).
    void set_presentation_delay_source(std::function<std::chrono::nanoseconds(core::Nanoseconds)> source) {
        std::lock_guard lock(mutex_);
        delay_source_ = std::move(source);
        last_released_.reset();
    }

    // #259: the audio slot a content time really plays in, as its playout
    // offset; nothing when no playout write holds it (only a delay
    // extrapolated across a gap or past the newest write). The freshness
    // cutoff (kVideoFreshnessBudget) is judged against that slot, whatever
    // the hold policy; with none a late frame is shown. Unset: the requested
    // delay stands for the slot. Called under the outlet's lock.
    void set_audio_slot_source(
        std::function<std::optional<std::chrono::nanoseconds>(core::Nanoseconds)> source) {
        std::lock_guard lock(mutex_);
        audio_slot_source_ = std::move(source);
    }

    // The longest hold (default kMaxPresentationDelay).
    void set_max_presentation_delay(std::chrono::milliseconds cap) {
        std::lock_guard lock(mutex_);
        max_delay_ = std::max(std::chrono::milliseconds{0}, cap);
    }

    // #255: held frames are stamped with and released by the phone's cadence
    // (VideoContentClock) instead of their arrival: content time + hold, on
    // the steady clock the session stamps arrivals with. A frame admitted after
    // that leaves at once, in order; none is held longer than the cap after its
    // arrival. Off keeps the arrival stamps. Without a hold nothing is paced.
    void set_phone_pacing(bool enabled) {
        std::lock_guard lock(mutex_);
        if (enabled) { pacing_.emplace(); } else { pacing_.reset(); }
        reset_late_video_locked();
        reset_mapping_locked();
        last_released_.reset();
    }

    // Media audio's content clock minus phone time over the interval since the
    // last call (AudioRenderWorker::take_media_mapping), for the
    // av_role_offset_ms of video_sent. Called under the outlet's lock.
    void set_audio_mapping_source(std::function<std::optional<std::uint64_t>()> source,
                                  std::function<std::optional<std::uint64_t>()> peek = {}) {
        std::lock_guard lock(mutex_);
        audio_mapping_source_ = std::move(source);
        audio_mapping_peek_ = std::move(peek);
    }

    // Whether audio plays, or did since its history was cleared. Without this
    // source it counts as playing. Called under the outlet's lock.
    void set_audio_started_source(std::function<bool()> source) {
        std::lock_guard lock(mutex_);
        audio_started_source_ = std::move(source);
    }

    // Frames that arrived after their paced slot and left at once.
    [[nodiscard]] std::uint64_t missed_slots() const {
        std::lock_guard lock(mutex_);
        return missed_slots_;
    }

    [[nodiscard]] std::optional<VideoContentClock::Stats> pacing_stats() const {
        std::lock_guard lock(mutex_);
        return pacing_ ? std::optional{pacing_->stats()} : std::nullopt;
    }

    // The newest video_sent offset, invalidated immediately at ingress on a
    // continuity fence, and how many video_sent records carried the field.
    [[nodiscard]] std::pair<std::uint64_t, std::string> role_offset_report() const {
        std::lock_guard lock(mutex_);
        return {role_offset_reports_, role_offset_};
    }
    [[nodiscard]] std::string role_offset_ms() const { return role_offset_report().second; }

    [[nodiscard]] std::uint64_t late_releases() const {
        std::lock_guard lock(mutex_);
        return late_releases_;
    }

    // The hold a frame with this timestamp would get now, before slewing.
    [[nodiscard]] std::chrono::nanoseconds presentation_delay_for(core::Nanoseconds content) const {
        std::lock_guard lock(mutex_);
        return requested_delay_locked(content);
    }

    [[nodiscard]] std::uint64_t capped_holds() const {
        std::lock_guard lock(mutex_);
        return capped_holds_;
    }

    [[nodiscard]] std::uint64_t ingress_units() const {
        std::lock_guard lock(mutex_);
        return ingress_units_;
    }

    [[nodiscard]] std::size_t delayed_units() const {
        std::lock_guard lock(mutex_);
        return delayed_.size();
    }

    [[nodiscard]] bool has_pending() const {
        std::lock_guard lock(mutex_);
        return !pending_queue_.empty() || !delayed_.empty();
    }

    [[nodiscard]] std::size_t pending_units() const {
        std::lock_guard lock(mutex_);
        return pending_queue_.size();
    }

    [[nodiscard]] std::size_t pending_bytes() const {
        std::lock_guard lock(mutex_);
        return pending_bytes_;
    }

    [[nodiscard]] ipc::IdrRecoveryCoordinator::RequestSnapshot idr_snapshot() const {
        std::lock_guard lock(mutex_);
        return idr_coordinator_.snapshot();
    }

    [[nodiscard]] core::Result<void> request_startup_idr() {
        std::unique_lock lock(mutex_);
        const DeferredMedia logs{*this, lock};
        // Advance stream identity so any older held or pending AU cannot suppress
        // requests, credit this new stream's startup wait, or arm deferred resync
        // (#259). Leave coordinator episode, failure backoff, and cooldowns intact.
        ++stream_epoch_;
        ingress_stream_.reset();
        reset_late_video_locked();
        if (pacing_) { pacing_->reset(); }
        resync_after_pending_epoch_.reset();
        if (!has_idr_request_hook_locked() || !projecting_locked()) { return {}; }
        startup_idr_wait_ = true;
        startup_without_consumer_ = !producer_.has_value();
        // Record the start even if a consumer request already opened an IDR wait.
        defer_media({}, "{\"event\":\"video_start\"}");
        idr_coordinator_.defer_escalation(now_locked() + ipc::kIdrStartupEscalationDelay);
        return maybe_request_idr_locked(lock, "video_start");
    }

    [[nodiscard]] core::Result<bool> request_idr_external(std::string_view reason) {
        std::unique_lock lock(mutex_);
        const DeferredMedia logs{*this, lock};
        if (idr_dispatching_.load(std::memory_order_acquire) ||
            !has_idr_request_hook_locked() || !projecting_locked()) {
            return false;
        }
        const auto now = now_locked();
        begin_idr_wait_locked(now, reason);
        return dispatch_idr_request_locked(lock, now, reason);
    }

    // Apply now (#221): as request_idr_external(), but the request is a focus
    // transition (once the transition cooldown allows) because the display
    // reopens its decoder on another path at this keyframe and the A26
    // ignores a plain IDR request.
    [[nodiscard]] core::Result<bool> request_idr_forced(std::string_view reason) {
        std::unique_lock lock(mutex_);
        const DeferredMedia logs{*this, lock};
        if (idr_dispatching_.load(std::memory_order_acquire) ||
            !has_idr_request_hook_locked() || !projecting_locked()) {
            return false;
        }
        const auto now = now_locked();
        begin_idr_wait_locked(now, reason);
        idr_coordinator_.force_transition();
        return dispatch_idr_request_locked(lock, now, reason);
    }

    // Releases held frames that are due without any session I/O (it may run
    // while the session is mid-send): an IDR request a release would make is
    // deferred to the next service_pending(). Window 12 (349.5 s): during a
    // Wi-Fi stall the session's outbound send blocked ~90 ms, the guarded
    // service_pending() was skipped, and the held frames left 90 ms late.
    // It stands down while an IDR request is being sent (idr_dispatching):
    // the frames held then are older than the keyframe just requested, and
    // the consumer drops them anyway (DeepSeek P3-2).
    [[nodiscard]] core::Result<void> release_held() {
        std::unique_lock lock(mutex_);
        const DeferredMedia logs{*this, lock};
        last_checkpoint_ = now_locked();
        // A release the timer thread could not complete fails the session
        // here (or in on_message() / service_pending(), whichever runs first).
        if (release_error_) { return std::exchange(release_error_, std::nullopt).value(); }
        if (idr_dispatching_.load(std::memory_order_acquire) || delayed_.empty()) { return {}; }
        const DeferIdr defer{defer_idr_};
        return release_due_locked(lock, now_locked(), "checkpoint");
    }

    // Window 14: the owner thread's checkpoint is not a clock. It went
    // 35-90 ms without running, every ~2 s, so held frames due in that time
    // left late (video_release_late, ~270 in 480 s). Receivers with video hold
    // enabled therefore also release held frames on a thread of their own that
    // sleeps until the front frame's due (re-checking at least every
    // kReleaseTimerSlice, since the hold source can move a due earlier). Like
    // release_held() it needs no session I/O: an IDR request it triggers
    // waits for service_pending(), and a delivery error is returned from the
    // next release_held().
    void start_release_timer() {
        std::lock_guard lock(mutex_);
        if (release_thread_.joinable()) { return; }
        release_stop_ = false;
        release_thread_ = std::thread([this] { release_loop(); });
    }

    void stop_release_timer() noexcept {
        {
            std::lock_guard lock(mutex_);
            release_stop_ = true;
        }
        release_cv_.notify_all();
        if (release_thread_.joinable()) {
            // The owner must join: the release loop still uses this outlet.
            assert(release_thread_.get_id() != std::this_thread::get_id());
            release_thread_.join();
        }
    }

    [[nodiscard]] core::Result<void> service_pending() {
        std::unique_lock lock(mutex_);
        const DeferredMedia logs{*this, lock};
        // A timer release that failed is surfaced by whichever entry point
        // runs first, before anything after the failed frame is released.
        if (release_error_) { return std::exchange(release_error_, std::nullopt).value(); }
        if (idr_dispatching_.load(std::memory_order_acquire)) { return {}; }
        if (deferred_idr_reason_) {
            const auto reason = std::exchange(deferred_idr_reason_, std::nullopt);
            // Only while the episode it was deferred for is still open.
            if (idr_coordinator_.waiting() && producer_.has_value()) {
                if (auto idr = maybe_request_idr_locked(lock, *reason); !idr) { return idr.error(); }
                if (idr_dispatching_.load(std::memory_order_acquire)) { return {}; }
            }
        }
        if (auto released = release_due_locked(lock, now_locked(), "service"); !released) {
            return released.error();
        }
        if (idr_dispatching_.load(std::memory_order_acquire) || !producer_.has_value()) { return {}; }
        if (!pending_queue_.empty()) {
            if (const auto drained = drain_pending_locked(lock); !drained) { return drained.error(); }
        }
        advance_late_video_locked(now_locked());
        if (producer_ && skip_reference_chain_ && !recovery_deadline_ &&
            !idr_coordinator_.forced_transition_owed()) {
            return maybe_request_idr_locked(lock, "late_video");
        }
        if (idr_coordinator_.forced_transition_owed() && projecting_locked()) {
            // Apply now (#221): a live path switch waits for a forced focus
            // transition. Asked during the transition cooldown, or after a
            // send that failed, it is still owed: keep driving it here, since
            // a phone that ignores nudges (the A26) sends no keyframe and no
            // other path asks again while deltas flow.
            if (auto idr = maybe_request_idr_locked(lock, "settings_apply"); !idr) { return idr.error(); }
            if (idr_dispatching_.load(std::memory_order_acquire)) { return {}; }
        }
        if (startup_idr_wait_ && producer_.has_value() && projecting_locked()) {
            // The phone can be silent while starting its encoder. Keep the
            // coordinator running even without a delta frame or consumer IPC.
            return maybe_request_idr_locked(lock, "video_start");
        }
        return {};
    }

    [[nodiscard]] bool attached() const {
        std::lock_guard lock(mutex_);
        return producer_.has_value();
    }

    // Pictures dropped here for any reason, over the outlet's life.
    [[nodiscard]] std::uint64_t dropped() const {
        std::lock_guard lock(mutex_);
        return dropped_;
    }

    void reset() noexcept { reset_stream("reset", false); }

    void retire_screen() noexcept { reset_stream("screen_hidden", true); }

private:
    void reset_stream(const char* reason, bool retire_picture) noexcept {
        std::unique_lock lock(mutex_);
        const DeferredMedia logs{*this, lock};
        clear_delayed_locked(reason);
        clear_pending_locked(/*abandon_partial=*/true, reason);
        // Keep the connection and its monotonic counters. Even an empty
        // queue needs a new reference chain after the decoder was hidden.
        if (retire_picture && producer_) producer_->abandon_partial_send();
        release_error_.reset();
        idr_coordinator_.reset();
        startup_idr_wait_ = false;
        deferred_idr_reason_.reset();
        last_released_.reset();
        had_backpressure_ = false;
        replaced_consumer_ = false;
        armed_late_consumer_ = false;
        profile_.reset();
        session_.reset();
        generation_.reset();
        ++stream_epoch_;
        // Only a screen retirement invalidates every earlier in-flight AU.
        // Ordinary stream changes can still release older pictures in order.
        if (retire_picture) screen_epoch_floor_ = stream_epoch_;
        ingress_stream_.reset();
        forget_classified_locked();
        if (pacing_) { pacing_->reset(); }
        reset_late_video_locked();
        reset_mapping_locked();
    }

public:
    [[nodiscard]] core::Result<void> on_message(const protocol::MessageView& message) override {
        std::unique_lock lock(mutex_);
        const DeferredMedia logs{*this, lock};
        if (release_error_) { return std::exchange(release_error_, std::nullopt).value(); }
        // Fence stream identity at ingress BEFORE releasing any due older AU (#259).
        const StreamKey ingress_key{
            message.header.video_profile, message.header.video_session, message.header.video_generation};
        const bool stream_changed = ingress_stream_ != ingress_key;
        if (ingress_stream_.has_value() && stream_changed) {
            ++stream_epoch_;
            resync_after_pending_epoch_.reset();
        }
        if (stream_changed) {
            reset_late_video_locked();
            if (pacing_) {
                pacing_->reset();
                reset_mapping_locked();
            }
        }
        ingress_stream_ = ingress_key;
        const std::uint64_t au_epoch = stream_epoch_;

        const auto now = now_locked();
        const std::uint64_t frame_id = ++sequence_;
        if (const auto& profile = ingress_key.profile; stream_changed && profile) {
            defer_media({}, "{\"event\":\"video_profile\",\"width\":" + std::to_string(profile->width)
                + ",\"height\":" + std::to_string(profile->height) + ",\"fps\":" + std::to_string(profile->fps)
                + ",\"codec\":\"" + protocol::codec_name(profile->codec)
                + "\",\"ingress_ns\":" + std::to_string(steady_ns(now))
                + ",\"stream_epoch\":" + std::to_string(au_epoch) + "}");
        }
        if (!message.payload.empty()) {
            saw_video_payload_ = true;
            const auto codec = message.header.video_profile ? message.header.video_profile->codec
                             : (profile_ ? profile_->codec : protocol::VideoCodec::h264);
            const std::span<const std::uint8_t> payload_u8{
                reinterpret_cast<const std::uint8_t*>(message.payload.data()), message.payload.size()};
            if (au_has_picture(payload_u8, codec)) {
                ++ingress_units_;
                defer_media("video_ingress", video_ingress_json(frame_id, steady_ns(now),
                    log_peer_timing_ ? &message : nullptr));
            }
        }
        const bool holding = delay_source_ || delay_.count() > 0;
        // Observe this AU before releasing or draining anything that can close
        // the report interval (pace_locked below, before any release). An
        // unpaced AU carries no mapping.
        if (pacing_ && !holding) { invalidate_mapping_locked(); }
        if (!holding && delayed_.empty()) { return deliver_locked(lock, message, au_epoch, frame_id); }
        DelayedMessage held{message.header, {}, now, now, now};
        held.keyframe = classify_locked(message);
        held.idr = held.keyframe && carries_decoder_start(
            std::span{reinterpret_cast<const std::uint8_t*>(message.payload.data()), message.payload.size()},
            message.header.video_profile ? message.header.video_profile->codec : protocol::VideoCodec::h264);
        held.stream_epoch = au_epoch;
        held.frame_id = frame_id;
        if (holding && pacing_ && !pace_locked(held)) {
            record_drop("video_freshness_unknown", frame_cadence(message.header.video_profile));
            return {};
        }
        if (auto released = release_due_locked(lock, now, "arrival"); !released) { return released.error(); }
        // Bounded hold: past it the oldest unit leaves early rather than grow.
        while (!delayed_.empty() && (delayed_.size() >= kMaxDelayedUnits ||
                                     delayed_bytes_ + message.payload.size() > kMaxDelayedBytes)) {
            if (auto released = release_front_locked(lock); !released) { return released.error(); }
        }
        if (!holding) {
            while (!delayed_.empty()) {
                if (auto released = release_front_locked(lock); !released) { return released.error(); }
            }
            if (retired_picture_locked(au_epoch, message.header)) return {};
            return deliver_locked(lock, message, au_epoch, frame_id);
        }
        if (retired_picture_locked(au_epoch, message.header)) return {};
        held.payload.assign(message.payload.begin(), message.payload.end());
        delayed_bytes_ += held.payload.size();
        delayed_.push_back(std::move(held));
        release_cv_.notify_all();
        // A zero hold releases it at once, still in order.
        return release_due_locked(lock, now, "arrival");
    }

private:
    // An IDR send drops the mutex and may run a hide at an I/O checkpoint.
    // The caller owns this AU on the stack, outside both queues just cleared.
    bool retired_picture_locked(std::uint64_t epoch, const protocol::MessageHeader& header) {
        if (epoch >= screen_epoch_floor_) return false;
        record_drop("screen_hidden", frame_cadence(header.video_profile));
        return true;
    }

    // A phone-paced AU released from the hold: its content time and the hold
    // it was released with (expired_locked); none: not phone-paced, no cutoff.
    struct PacedRelease final {
        core::Nanoseconds content;
        std::chrono::nanoseconds hold;
        std::uint32_t budget_ns{};
    };
    using Freshness = std::optional<PacedRelease>;

    struct StreamKey final {
        std::optional<protocol::VideoProfile> profile{};
        std::optional<std::int32_t> session{};
        std::optional<std::uint64_t> generation{};

        [[nodiscard]] friend bool operator==(const StreamKey&, const StreamKey&) noexcept = default;
    };

    struct MappedStamp final {
        std::uint64_t epoch;
        std::uint64_t offset; // stamp minus phone time, modulo 2^64
    };

    [[nodiscard]] core::Result<void> deliver_locked(std::unique_lock<std::mutex>& lock,
                                                    const protocol::MessageView& message,
                                                    std::uint64_t au_epoch,
                                                    std::uint64_t frame_id,
                                                    std::optional<bool> classified = {},
                                                    Freshness freshness = {},
                                                    bool decoder_start = false,
                                                    std::optional<MappedStamp> mapping = {}) {
        const bool released = classified.has_value(); // from the hold
        const auto releasing = std::exchange(releasing_, std::nullopt);
        if (!producer_.has_value()) {
            ++dropped_before_consumer_;
            record_drop("no_consumer", frame_cadence(message.header.video_profile));
            return {};
        }
        if (message.header.video_profile != profile_ || message.header.video_session != session_ || message.header.video_generation != generation_) {
            if (!pending_queue_.empty()) {
                // Stream epoch/profile changed while AUs were held: drop held frames,
                // record lifecycle drops, and force waiting_idr on the retained producer
                // so non-IDR frames from the new epoch cannot splice in.
                clear_pending_locked(/*abandon_partial=*/true, "stream_reset");
            }
            profile_ = message.header.video_profile;
            session_ = message.header.video_session;
            generation_ = message.header.video_generation;
            if (profile_) {
                configure_buffer_locked(*profile_);
            }
        }
        // Flush any held AUs before admitting the new AU so access-unit order is
        // strictly preserved. If draining overflows, waiting_idr is entered and
        // the incoming AU obeys waiting_idr below.
        if (!pending_queue_.empty()) {
            const auto drained = drain_pending_locked(lock);
            if (!drained) {
                if (released) { record_drop("release_error", frame_cadence(profile_)); }
                return drained.error();
            }
            if (retired_picture_locked(au_epoch, message.header)) return {};
            if (!producer_.has_value()) {
                ++dropped_before_consumer_;
                record_drop("no_consumer", frame_cadence(message.header.video_profile));
                return {};
            }
        }

        if (drop_late_video_locked(au_epoch, freshness,
                                   decoder_start, message.header.video_profile, !pending_queue_.empty())) {
            return {};
        }

        // Validate against the negotiated consumer AU cap before copying the payload.
        if (message.payload.size() > producer_->limits().max_access_unit_bytes) {
            if (pending_queue_.empty()) {
                if (released) { record_drop("release_error", frame_cadence(profile_)); }
                return Error{ErrorCode::transport_oversize_frame};
            }
            // Blocked producer: keep the phone session and AAP ACK alive by
            // recording a typed diagnostic, counting the rejected AU once,
            // retiring the broken reference chain, and requesting a new key.
            defer_media("video_oversize_access_unit",
                        "{\"event\":\"video_oversize_access_unit\",\"code\":\"transport_oversize_frame\",\"bytes\":" +
                            std::to_string(message.payload.size()) + ",\"limit_bytes\":" +
                            std::to_string(producer_->limits().max_access_unit_bytes) + "}");
            clear_pending_locked(/*abandon_partial=*/true, "backpressure");
            clear_delayed_locked("backpressure");
            if (producer_.has_value()) {
                producer_->enter_waiting_idr_on_backpressure();
            }
            had_backpressure_ = true;
            record_drop("oversize_access_unit", frame_cadence(profile_));
            if (auto idr = maybe_request_idr_locked(lock, "oversize_access_unit"); !idr) {
                return idr.error();
            }
            return {};
        }

        std::vector<std::uint8_t> payload;
        payload.reserve(message.payload.size());
        for (const std::byte byte : message.payload) {
            payload.push_back(std::to_integer<std::uint8_t>(byte));
        }
        const auto effective_profile =
            message.header.video_profile ? message.header.video_profile : profile_;
        const bool is_idr = classified ? *classified : classify_locked(message);
        if (releasing) {
            auto record = *releasing;
            record.frame = frame_id;
            static_cast<void>(release_log_->push(record));
        }
        const std::uint64_t timestamp_ns =
            static_cast<std::uint64_t>(message.header.timestamp.count);
        const auto now = now_locked();
        const auto budget = ipc::recommended_backpressure_budget(effective_profile);

        if (!pending_queue_.empty()) {
            const auto age = now - pending_queue_.front().enqueued_at;
            if (age >= budget.max_age) {
                return overflow_backpressure_locked(lock, /*extra_drops=*/1);
            }
            if (pending_bytes_ + payload.size() > budget.max_bytes) {
                if (pending_bytes_ > budget.max_bytes) {
                    // An admitted above-tier AU is in flight within its hold
                    // window: keep it eligible to complete, drop the incoming
                    // picture, and schedule resync after the in-flight AU finishes
                    // when the dropped AU belongs to the active stream. The in-flight
                    // AU may be a stale one from before a same-metadata restart: if it
                    // is a key, completing it reopens the producer, so the active
                    // stream's lost reference must still gate what follows. A dropped
                    // stale AU arms nothing.
                    record_drop("backpressure", frame_cadence(profile_));
                    if (au_epoch == stream_epoch_) {
                        resync_after_pending_epoch_ = stream_epoch_;
                        had_backpressure_ = true;
                        return maybe_request_idr_locked(lock, "backpressure");
                    }
                    return {};
                }
                return overflow_backpressure_locked(lock, /*extra_drops=*/1);
            }
            enqueue_pending_locked(frame_id, timestamp_ns, is_idr, au_epoch, mapping,
                                   std::move(payload), message.header.video_profile, now, budget,
                                   freshness, decoder_start);
            return {};
        }

        const auto sent = producer_->try_send_access_unit(ipc::VideoSendRequest{
            frame_id, timestamp_ns, is_idr, payload, message.header.video_profile,
            freshness ? freshness->budget_ns : 0U});
        if (!sent) {
            if (handle_transport_error_locked(sent.error(), /*extra_drops=*/1)) {
                return {};
            }
            if (released) { record_drop("release_error", frame_cadence(profile_)); }
            return sent.error();
        }
        switch (sent.value()) {
        case ipc::TrySendStatus::would_block: {
            // #85 PR 3: pending_queue_ is empty and payload.size() <= negotiated
            // max_access_unit_bytes (<= kMaxAccessUnitBytes = 4 MiB). Always admit
            // one valid AU so a large keyframe or negotiated-boundary AU is never
            // dropped solely because it met a full socket; max_age and multi-AU
            // max_bytes still apply.
            const ipc::VideoBackpressureBudget effective_budget{
                std::max(budget.max_bytes, payload.size()), budget.max_age};
            enqueue_pending_locked(frame_id, timestamp_ns, is_idr, au_epoch, mapping,
                                   std::move(payload), message.header.video_profile, now,
                                   effective_budget, freshness, decoder_start);
            return {};
        }
        case ipc::TrySendStatus::dropped_waiting_idr: {
            record_drop("waiting_idr", frame_cadence(profile_));
            const bool past_startup_grace =
                producer_installed_at_.has_value() &&
                (now - *producer_installed_at_) >= ipc::kIdrStartupGrace;
            if (had_backpressure_ || units_ > 0 || replaced_consumer_ ||
                armed_late_consumer_ || past_startup_grace) {
                if (auto idr = maybe_request_idr_locked(lock, "waiting_idr"); !idr) {
                    return idr.error();
                }
            }
            return {};
        }
        case ipc::TrySendStatus::sent:
            note_au_sent_locked(is_idr, au_epoch, now, mapping);
            break;
        }
        return {};
    }

public:
    void install(ipc::VideoProducer producer) {
        std::unique_lock lock(mutex_);
        const DeferredMedia logs{*this, lock};
        // Frames held for the playout delay belonged to the old consumer (F12),
        // and so does any IDR request deferred for it.
        if (producer_.has_value()) {
            clear_delayed_locked("consumer_replaced");
        } else if (!delayed_.empty() && producer.last_frame_id() >= delayed_.front().frame_id) {
            clear_delayed_locked("consumer_replaced");
        }
        deferred_idr_reason_.reset();
        last_released_.reset();
        release_error_.reset(); // the timer's error belonged to the old consumer
        clear_pending_locked(/*abandon_partial=*/false, "consumer_replaced");
        // Endpoint events fire once per access unit (audit L13), so they are media
        // telemetry: rate-limited and never waiting for the sink. The producer only
        // observes send_started; receive_completed is a consumer-side kind.
        producer.set_observer([this](const ipc::VideoEndpoint& event) {
            defer_media(event.kind == ipc::VideoEndpointKind::send_started ? "video_ipc_send"
                                                                           : "video_ipc_receive",
                        ipc::video_endpoint_json(event));
        });
        if (producer_.has_value()) {
            producer_->close();
        }
        if (had_producer_) {
            replaced_consumer_ = true;
        }
        if (dropped_before_consumer_ > 0 || profile_.has_value()) {
            armed_late_consumer_ = true;
            dropped_before_consumer_ = 0;
        }
        // A start with no consumer attached (#204): its wait's escalation clock
        // starts at this install, not at the video start, so the first consumer
        // is not met by an immediate focus transition.
        if (std::exchange(startup_without_consumer_, false) && startup_idr_wait_ &&
            !producer_.has_value()) {
            idr_coordinator_.restart_startup_escalation(now_locked() + ipc::kIdrStartupEscalationDelay);
        }
        had_producer_ = true;
        had_backpressure_ = false;
        producer_installed_at_ = now_locked();
        sequence_ = std::max(sequence_, producer.last_frame_id());
        producer_.emplace(std::move(producer));
        if (profile_) {
            configure_buffer_locked(*profile_);
        }
    }

    // Clear the currently installed consumer producer without shutting down
    // the outlet itself (used when the supervisor detects peer disconnect).
    void clear_producer() noexcept {
        std::unique_lock lock(mutex_);
        const DeferredMedia logs{*this, lock};
        if (!producer_.has_value()) {
            return;
        }
        clear_delayed_locked("consumer_disconnected");
        clear_pending_locked(/*abandon_partial=*/false, "consumer_disconnected");
        release_error_.reset();
        deferred_idr_reason_.reset();
        last_released_.reset();
        producer_->close();
        producer_.reset();
        idr_coordinator_.reset();
        startup_idr_wait_ = false;
        had_backpressure_ = false;
        armed_late_consumer_ = false;
        producer_installed_at_.reset();
    }

    void close() noexcept {
        stop_release_timer();
        std::unique_lock lock(mutex_);
        const DeferredMedia logs{*this, lock};
        clear_delayed_locked("closed");
        clear_pending_locked(/*abandon_partial=*/false, "closed");
        release_error_.reset();
        deferred_idr_reason_.reset();
        last_released_.reset();
        emit_ingress_summary();
        emit_drops(true);
        idr_coordinator_.reset();
        startup_idr_wait_ = false;
        had_backpressure_ = false;
        replaced_consumer_ = false;
        armed_late_consumer_ = false;
        dropped_before_consumer_ = 0;
        producer_installed_at_.reset();
        if (producer_.has_value()) {
            producer_->close();
            producer_.reset();
        }
    }

private:
    struct DelayedMessage final {
        protocol::MessageHeader header{};
        std::vector<std::byte> payload{};
        std::chrono::steady_clock::time_point arrived{}; // here
        // What the hold counts from: `arrived`, or with phone pacing the
        // content time, which header.timestamp then carries.
        std::chrono::steady_clock::time_point content{};
        // What the cap counts from with phone pacing: the session's arrival.
        std::chrono::steady_clock::time_point ingress{};
        bool keyframe{};
        bool idr{}; // a keyframe of the current stream that starts any decoder (#257)
        std::uint64_t stream_epoch{}; // stream identity at ingress (#259)
        std::uint64_t frame_id{}; // assigned at ingress so drops and paints share one identity
        std::optional<MappedStamp> mapping{};
        bool check_freshness{};
    };

    // Whether the access unit is a keyframe. Once per unit, in arrival order:
    // AV1's answer depends on the sequence headers before it.
    [[nodiscard]] bool classify_locked(const protocol::MessageView& message) {
        const auto& header = message.header;
        if (header.video_profile != classified_profile_ || header.video_session != classified_session_ ||
            header.video_generation != classified_generation_) {
            classified_profile_ = header.video_profile;
            classified_session_ = header.video_session;
            classified_generation_ = header.video_generation;
            av1_reduced_ = false;
        }
        return is_idr_au(std::span{reinterpret_cast<const std::uint8_t*>(message.payload.data()), message.payload.size()},
                         header.video_profile ? header.video_profile->codec : protocol::VideoCodec::h264,
                         &av1_reduced_);
    }

    void forget_classified_locked() noexcept {
        classified_profile_.reset();
        classified_session_.reset();
        classified_generation_.reset();
        av1_reduced_ = false;
    }

    // #257: a keyframe of the current stream is on its way through the hold.
    // It carries its own decoder configuration (one that does not may mean
    // nothing to a consumer that attached late, so it stops no request), and
    // its release ends any wait open now: frames leave in order, so whatever was
    // lost to open it (on the socket, in the consumer, before the first frame)
    // had left before the keyframe will. Losses that take held frames with them
    // (disconnect, replacement, overflow, reset) clear delayed_, and a newer
    // stream's start or first frame makes its keyframe not count.
    [[nodiscard]] bool keyframe_held_locked() const {
        return std::any_of(delayed_.begin(), delayed_.end(), [&](const DelayedMessage& held) {
            return held.idr && held.stream_epoch == stream_epoch_ && !expired_locked(held);
        }) || (skip_reference_chain_ &&
            std::any_of(pending_queue_.begin(), pending_queue_.end(), [&](const PendingAccessUnit& item) {
                return item.decoder_start && item.stream_epoch == stream_epoch_ &&
                    !(item.freshness && expired_locked(*item.freshness));
            }));
    }

    // Every phone-paced picture has this allowance for decode and paint past
    // its slot: the later of its audio's (the requested delay, before capping
    // or slewing) and its own (the hold it was released with, which the
    // down-slew can keep above the request). Past it the AU would show after
    // its audio has played. Deadline-aware displays can still decode it.
    static constexpr std::chrono::milliseconds kVideoFreshnessBudget{80};
    // Wait briefly for another AU and for a recovery key in the same burst.
    // The adjacent phone timestamps must still look like a video cadence.
    static constexpr std::chrono::milliseconds kLateBurstWindow{80};
    static constexpr std::int64_t kBurstMaxStepUs = 100'000;

    struct BurstSample final {
        std::uint64_t phone_us;
        std::int64_t arrival_ns;
    };

    // The one expiry rule (kVideoFreshnessBudget), for every question of
    // whether a phone-paced AU is stale: at dispatch, on a socket retry,
    // whether a held key will still be admitted, at ingress. It derives every
    // input from the AU itself: the covered audio slot of its content (or the
    // requested delay without a slot source), its own hold (the one it was
    // released with), and the budget.
    [[nodiscard]] std::uint32_t presentation_budget_locked(const PacedRelease& au) const {
        auto slot = requested_delay_locked(au.content);
        if (audio_slot_source_) {
            const auto covered = audio_slot_source_(au.content);
            if (!covered) { return au.budget_ns; } // retain coverage across socket retries
            slot = *covered;
        }
        const auto budget = std::max(slot, au.hold) + kVideoFreshnessBudget;
        return static_cast<std::uint32_t>(std::clamp<std::int64_t>(budget.count(), 1, 0x7fffffff));
    }

    [[nodiscard]] bool expired_locked(const PacedRelease& au) const {
        const auto budget = presentation_budget_locked(au);
        return budget && steady_ns(now_locked()) - au.content.count > budget;
    }

    // An AU still in the hold (or arriving): the hold it would be released
    // with now (front_hold_locked: cap and slew included).
    [[nodiscard]] bool expired_locked(const DelayedMessage& au) const {
        return au.check_freshness && expired_locked(PacedRelease{au.header.timestamp, front_hold_locked(au).hold});
    }

    void reset_late_video_locked() noexcept {
        catchup_start_.reset();
        recovery_deadline_.reset();
        burst_sample_.reset();
        last_paced_arrival_.reset();
        retain_mapping_ = false;
        skip_reference_chain_ = false;
        relock_from_key_ = false;
    }

    void report_freshness_locked(bool unknown) {
        if (std::exchange(freshness_unknown_, unknown) == unknown) { return; }
        defer_media({}, unknown ? R"({"event":"video_freshness","freshness":null})"
                                : R"({"event":"video_freshness","freshness":"mapped"})");
    }

    void retire_video_chain_locked() noexcept {
        skip_reference_chain_ = true;
        last_released_.reset();
        if (producer_) { producer_->abandon_partial_send(); }
    }

    void start_late_video_locked(std::chrono::steady_clock::time_point now) {
        clear_delayed_locked("late_video");
        clear_pending_locked(/*abandon_partial=*/false, "late_video");
        retire_video_chain_locked();
        recovery_deadline_ = now + kLateBurstWindow;
        burst_sample_.reset();
        retain_mapping_ = false;
        invalidate_mapping_locked();
        report_freshness_locked(true);
    }

    void advance_late_video_locked(std::chrono::steady_clock::time_point now) {
        if (!recovery_deadline_ || now < *recovery_deadline_) { return; }
        recovery_deadline_.reset();
        burst_sample_.reset();
        if (freshness_unknown_) {
            pacing_->reset();
            last_paced_arrival_.reset();
            relock_from_key_ = true;
        }
    }

    [[nodiscard]] bool drop_late_video_locked(
        std::uint64_t epoch, Freshness& freshness, bool decoder_start,
        const std::optional<protocol::VideoProfile>& profile, bool can_queue = false) {
        // The one gate every AU passes on its way out (a release from the
        // hold, a send, a socket retry): the cutoff comes first, whatever
        // stream the AU belongs to.
        const bool current = epoch == stream_epoch_;
        if (freshness) { freshness->budget_ns = presentation_budget_locked(*freshness); }
        const auto age = freshness ? steady_ns(now_locked()) - freshness->content.count : 0;
        const bool expired = freshness && freshness->budget_ns && age > freshness->budget_ns;
        // Preserve up to one second of references on an intact chain. Bound
        // both age and work: a continuously late stream must eventually
        // request a key. Count completed sends, never gate visits or retries.
        if (current && !expired) { catchup_start_.reset(); }
        if (current && expired && !catchup_start_) { catchup_start_ = units_; }
        const bool catchup = current && expired && !skip_reference_chain_ &&
            producer_ && producer_->limits().presentation_deadlines &&
            age <= 1'050'000'000 && units_ - *catchup_start_ < 64;
        if (expired && !catchup) {
            if (current) {
                if (can_queue) { clear_pending_locked(/*abandon_partial=*/false, "late_video"); }
                retire_video_chain_locked();
            } else {
                // An older stream's expiry retires its own chain, not the
                // current one: the rest of it depends on this AU.
                retired_epoch_ = std::max(retired_epoch_, epoch);
            }
            record_drop("late_video", frame_cadence(profile));
            return true;
        }
        if (!current) {
            if (skip_reference_chain_ || epoch <= retired_epoch_) {
                record_drop("late_video_reference", frame_cadence(profile));
                return true;
            }
            return false;
        }
        // A dependent AU can wait behind a pending key. The socket drain
        // applies this gate again after that key has either sent or expired.
        if (skip_reference_chain_ && !decoder_start && !can_queue) {
            record_drop("late_video_reference", frame_cadence(profile));
            return true;
        }
        return false;
    }

    // The one ingress recovery transition: whether this phone-paced AU is
    // admitted, for every AU while recovery runs, including the one that
    // opened it. Unless timing corroborates a backlog, a self-configuring key
    // ends recovery and starts a new mapping at its arrival, whatever phone
    // time it carries (none included); freshness stays unknown until
    // advancing, comparable timestamps return. Timing never holds back the
    // picture. In the window:
    //  - an AU that opens it with a projection (advancing within
    //    kBurstMaxStepUs of the pre-stall mapping) is its first burst sample;
    //    that projection is what opened recovery, so it is dropped;
    //  - a later AU at a burst cadence from that sample corroborates backlog:
    //    the pre-stall mapping is kept and the dispatch cutoff judges it;
    //  - any other AU is ambiguous and gets the arrival fallback above.
    [[nodiscard]] bool admit_locked(const DelayedMessage& held,
                                    const std::optional<VideoContentClock::Projection>& projection,
                                    std::int64_t lag, const BurstSample& sample, bool opened) {
        const auto relock = [&] {
            if (!held.idr) { return false; }
            relock_from_key_ = false;
            recovery_deadline_.reset();
            burst_sample_.reset();
            pacing_->reset();
            last_paced_arrival_.reset();
            retain_mapping_ = false;
            return true;
        };
        if (relock_from_key_) { return relock(); }
        if (!freshness_unknown_ || !recovery_deadline_) { return true; }
        if (opened) {
            if (!projection || projection->step_us > kBurstMaxStepUs) { return relock(); }
            burst_sample_ = sample;
            return false;
        }
        const auto step = burst_sample_
            ? static_cast<std::int64_t>(sample.phone_us - burst_sample_->phone_us) : 0;
        const auto ingress_step = burst_sample_ ? sample.arrival_ns - burst_sample_->arrival_ns : 0;
        if (!burst_sample_ || !projection || step <= 0 || step > kBurstMaxStepUs || ingress_step < 0 ||
            lag < -VideoContentClock::kMaxEarlyNs) {
            burst_sample_.reset();
            return relock();
        }
        // Phone content must gain on ingress during the bounded window.
        if (ingress_step > step * 500) { return relock(); }
        retain_mapping_ = true;
        report_freshness_locked(false);
        return true;
    }

    [[nodiscard]] bool pace_locked(DelayedMessage& held) {
        auto& header = held.header;
        // Absolute, not from `now`: the time from the session to here differs
        // from frame to frame and must not move (or reorder) the deadlines.
        const auto point = [](std::int64_t ns) {
            return std::chrono::steady_clock::time_point{
                std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::nanoseconds{ns})};
        };
        // This AU as the pre-stall mapping would place it.
        const auto expired_as_projected = [&](std::int64_t content_ns) {
            auto probe = held;
            probe.header.timestamp = {content_ns};
            probe.ingress = std::min(point(header.timestamp.count), held.arrived);
            probe.content = std::min(point(content_ns),
                                     held.arrived + std::chrono::nanoseconds{VideoContentClock::kMaxLeadNs});
            probe.check_freshness = true;
            return expired_locked(probe);
        };
        advance_late_video_locked(held.arrived);
        const auto arrival = header.timestamp.count;
        const auto projection = pacing_->project(header.peer_timestamp_us);
        const auto lag = projection ? arrival - projection->content_ns : 0;
        const BurstSample sample{header.peer_timestamp_us, arrival};
        // Open recovery when this AU shows a stall; then decide it like any AU
        // of the window (admit_locked).
        const bool in_recovery = relock_from_key_ || (freshness_unknown_ && recovery_deadline_);
        const bool opens = !in_recovery &&
            (retain_mapping_ ? (!projection || lag < -VideoContentClock::kMaxEarlyNs)
                             : (projection
                                 ? std::chrono::nanoseconds{lag} > kVideoFreshnessBudget &&
                                     pacing_->would_reanchor_late(arrival, lag) &&
                                     expired_as_projected(projection->content_ns)
                                 : last_paced_arrival_ &&
                                     arrival - *last_paced_arrival_ > VideoContentClock::kMaxLateNs));
        if (opens) { start_late_video_locked(held.arrived); }
        if (!admit_locked(held, projection, lag, sample, opens)) { return false; }

        // The lead a restarted mapping may take is what the cap leaves.
        const auto room = std::chrono::nanoseconds{max_delay_} - requested_delay_locked(header.timestamp);
        const auto paced = pacing_->stats().paced;
        held.check_freshness = true; // every phone-paced AU meets the cutoff at dispatch
        using Continuity = VideoContentClock::Continuity;
        const bool was_suspect = pacing_->continuity() == Continuity::suspect;
        header.timestamp = {pacing_->map(header.peer_timestamp_us, arrival, room.count(), true, retain_mapping_)};
        const auto continuity = pacing_->continuity();
        if (retain_mapping_ && lag <= VideoContentClock::kMaxEarlyNs) { retain_mapping_ = false; }
        // The current AU has not entered the dispatched interval. Preserve a
        // valid pre-step comparison even between video_sent reports. Never
        // bootstrap from samples collected behind an existing fence.
        if (!last_role_basis_ && !basis_uncertain_ && !was_suspect && audio_mapping_peek_
            && (pacing_->stats().paced == paced || continuity == Continuity::suspect)) {
            if (const auto video = video_mapping_.mean()) {
                if (const auto audio = audio_mapping_peek_()) { last_role_basis_ = *audio - *video; }
            }
        }
        if (pacing_->stats().paced == paced) {
            // Every re-anchor of the video clock lands here, whatever caused
            // it: a clock restart, a recovery relock or timeout (#259), an
            // untimed frame. The new mapping cannot be compared with audio on
            // the old basis until audio corroborates it. Only a new stream
            // (reset_mapping_locked, which forgets the basis) starts fresh, and
            // a restart before any audio: there is no relationship yet to lose
            // or to corroborate (#186, a late startup burst withheld the offset
            // for a whole session).
            ++mapping_epoch_;
            video_mapping_ = {};
            if (last_role_basis_ || ((continuity == Continuity::phase_change || was_suspect)
                                     && audio_heard_locked())) {
                basis_uncertain_ = true;
            }
            invalidate_mapping_locked();
        } else {
            if (continuity == Continuity::suspect || was_suspect) { invalidate_mapping_locked(); }
            if (freshness_unknown_ && !recovery_deadline_ && projection && last_paced_arrival_) {
                // A fallback key can restart decode. Keep freshness unknown until
                // another timestamp advances at a cadence consistent with ingress.
                const auto ingress_step = arrival - *last_paced_arrival_;
                if (ingress_step >= projection->step_us * 500 && ingress_step <= projection->step_us * 1500) {
                    report_freshness_locked(false);
                }
            }
        }
        last_paced_arrival_ = header.peer_timestamp_us != 0 ? std::optional{arrival} : std::nullopt;
        if (header.peer_timestamp_us != 0 && continuity == Continuity::steady) {
            held.mapping = MappedStamp{mapping_epoch_, static_cast<std::uint64_t>(header.timestamp.count)
                                                       - header.peer_timestamp_us * 1'000};
        }
        held.ingress = std::min(point(arrival), held.arrived);
        held.content = std::min(point(header.timestamp.count),
                                held.arrived + std::chrono::nanoseconds{VideoContentClock::kMaxLeadNs});
        return true;
    }

    // Above the cap the hold is clipped (and logged). The default bounds touch
    // latency and keeps 600 ms of the drive smoke's 1.0 s waiting_idr budget;
    // the drift rules shed a backlog above 350 ms so the audio offset stays
    // under it. Lossless playout (both receivers' default) keeps every sample
    // and raises the cap instead (tools/media_playout_options.hpp,
    // kLosslessVideoHoldCap).
    static constexpr std::chrono::milliseconds kMaxPresentationDelay{400};

    [[nodiscard]] std::chrono::nanoseconds requested_delay_locked(core::Nanoseconds content) const {
        return std::max(std::chrono::nanoseconds{0}, delay_source_ ? delay_source_(content) : delay_);
    }

    // The hold of the frame at the front of the queue, decided when it is
    // checked for release (the audio it pairs with may have been written
    // since it arrived: a phone delivering in groups is up to a group late).
    // It never falls faster than half the content spacing below the hold of
    // the frame released before it, so content + hold only ever rises.
    // Read the source once per check and record whether either cap clips the hold.
    struct FrontHold final {
        std::chrono::nanoseconds hold;
        std::chrono::nanoseconds requested;
        bool capped;
    };
    [[nodiscard]] FrontHold front_hold_locked(const DelayedMessage& front) const {
        const auto requested = requested_delay_locked(front.header.timestamp);
        auto hold = std::min(requested, std::chrono::nanoseconds{max_delay_});
        bool capped = hold < requested;
        if (last_released_) {
            const auto spacing = std::chrono::duration_cast<std::chrono::nanoseconds>(
                front.content - last_released_->content);
            hold = std::max(hold, last_released_->hold - std::max(std::chrono::nanoseconds{0}, spacing) / 2);
        }
        if (pacing_) {
            // Both bounds only rise from frame to frame, so the slot does too.
            const auto left = std::max(std::chrono::nanoseconds{0},
                std::chrono::duration_cast<std::chrono::nanoseconds>(front.ingress + max_delay_ - front.content));
            capped = capped || left < hold;
            hold = std::min(hold, left);
        }
        return {hold, requested, capped};
    }

    void note_released_locked(const DelayedMessage& front, std::chrono::nanoseconds hold) {
        last_released_ = ReleasedHold{front.content, hold};
    }

    // Counts and logs a frame whose hold a cap clips (once per
    // frame, when it is released with the capped hold).
    void note_capped_locked(std::chrono::nanoseconds requested) {
        ++capped_holds_;
        if (capped_holds_ == 1 || capped_holds_ % 30 == 0) {
            defer_media("video_hold_capped", "{\"event\":\"video_hold_capped\",\"requested_ms\":" +
                  std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(requested).count()) +
                  ",\"cap_ms\":" + std::to_string(max_delay_.count()) +
                  ",\"capped_frames\":" + std::to_string(capped_holds_) + "}");
        }
    }

    // 700 ms (the longest cap) at 60 fps is 42 units; the byte bound covers
    // IDR-heavy bursts.
    static constexpr std::size_t kMaxDelayedUnits = 64;
    static constexpr std::size_t kMaxDelayedBytes = std::size_t{32} * 1024 * 1024;

    // Releases the front frame with its hold (computed once, by the caller
    // or here); a capped frame is counted when its capped hold is applied.
    [[nodiscard]] core::Result<void> release_front_locked(std::unique_lock<std::mutex>& lock,
                                                          std::optional<FrontHold> hold = {},
                                                          const char* by = nullptr) {
        const auto applied = hold ? *hold : front_hold_locked(delayed_.front());
        auto item = std::move(delayed_.front());
        delayed_.pop_front();
        delayed_bytes_ -= item.payload.size();
        Freshness freshness = item.check_freshness
            ? Freshness{PacedRelease{item.header.timestamp, applied.hold}} : Freshness{};
        if (drop_late_video_locked(item.stream_epoch, freshness,
                                   item.idr, item.header.video_profile, !pending_queue_.empty())) {
            return {};
        }
        if (applied.capped) { note_capped_locked(applied.requested); }
        if (by) { note_due_release_locked(item, applied.hold, now_locked(), by); }
        note_released_locked(item, applied.hold);
        if (release_log_) {
            // Finished with the frame id in deliver_locked, where it is assigned.
            releasing_ = ReleaseRecord{0, static_cast<std::uint64_t>(item.header.timestamp.count),
                                       item.stream_epoch, steady_ns(item.content + std::chrono::duration_cast<
                                           std::chrono::steady_clock::duration>(applied.hold)),
                                       steady_ns(item.arrived), steady_ns(now_locked())};
        }
        try {
            return deliver_locked(lock, protocol::MessageView{item.header, item.payload},
                                  item.stream_epoch, item.frame_id, item.keyframe,
                                  freshness, item.idr, item.mapping);
        } catch (const std::bad_alloc&) {
            record_drop("release_error", frame_cadence(profile_));
            throw;
        }
    }

    void note_due_release_locked(const DelayedMessage& item, std::chrono::nanoseconds hold,
                                 std::chrono::steady_clock::time_point now, const char* by) {
        const auto slot = item.content + std::chrono::duration_cast<std::chrono::steady_clock::duration>(hold);
        // A paced frame can arrive after its slot: that is the link's
        // lateness, counted apart from a late release.
        const auto due = std::max(slot, item.arrived);
        if (pacing_ && slot < item.arrived) { ++missed_slots_; }
        // Count and log any release more than 20 ms after its due, with
        // the path that released it and how long ago the owner's
        // checkpoint last ran (windows 13 and 14). Logged after the
        // outlet's lock is released.
        if (now - due > kLateRelease) {
            ++late_releases_;
            if (late_releases_ == 1 || late_releases_ % 30 == 0) {
                const auto ms = [](auto d) {
                    return std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(d).count());
                };
                defer_media("video_release_late", "{\"event\":\"video_release_late\",\"late_ms\":" +
                      ms(now - due) + ",\"late_releases\":" + std::to_string(late_releases_) +
                      ",\"by\":\"" + by + "\",\"checkpoint_gap_ms\":" +
                      (last_checkpoint_ ? ms(std::max(now - *last_checkpoint_,
                                                       std::chrono::steady_clock::duration::zero()))
                                        : std::string{"null"}) + "}");
            }
        }
    }

    [[nodiscard]] core::Result<void> release_due_locked(std::unique_lock<std::mutex>& lock,
                                                        std::chrono::steady_clock::time_point now,
                                                        const char* by) {
        while (!delayed_.empty() && !idr_dispatching_.load(std::memory_order_acquire)) {
            const auto hold = front_hold_locked(delayed_.front());
            const auto slot = delayed_.front().content
                + std::chrono::duration_cast<std::chrono::steady_clock::duration>(hold.hold);
            if (slot > now) { break; }
            if (auto released = release_front_locked(lock, hold, by); !released) { return released.error(); }
        }
        return {};
    }

    // Sets defer_idr_ for one release pass: an IDR request it triggers waits
    // for service_pending() on the session's own turn.
    struct DeferIdr final {
        bool& flag;
        explicit DeferIdr(bool& value) : flag(value) { flag = true; }
        ~DeferIdr() { flag = false; }
        DeferIdr(const DeferIdr&) = delete;
        DeferIdr& operator=(const DeferIdr&) = delete;
    };

    // Capture records under the outlet lock, then hand off the batch before
    // invoking any sink. Empty batches need no unlock/re-lock cycle. Every
    // `kind` is a string literal (static storage), so the view outlives the batch.
    using LogBatch = std::vector<std::pair<std::string_view, std::string>>;
    void defer_media(std::string_view kind, std::string line) {
        deferred_media_.emplace_back(kind, std::move(line));
    }

    void flush_deferred_media(std::unique_lock<std::mutex>& lock) noexcept {
        if (deferred_media_.empty()) { return; }
        const auto lines = std::exchange(deferred_media_, {});
        const auto ticket = next_log_ticket_++;
        lock.unlock();

        // The timer and owner can both flush. Keep state order, especially
        // the IDR openers and recovery that the performance parser pairs.
        // Wait for the other sink call only after dropping the outlet lock.
        for (auto turn = log_turn_.load(std::memory_order_acquire); turn != ticket;
             turn = log_turn_.load(std::memory_order_acquire)) {
            log_turn_.wait(turn, std::memory_order_acquire);
        }
        for (const auto& [kind, line] : lines) {
            try {
                if (kind.empty()) { log_(line); }
                else { media(kind, line); }
            } catch (...) {
                // Telemetry failure must not interrupt media delivery or cleanup.
            }
        }
        log_turn_.store(ticket + 1, std::memory_order_release);
        log_turn_.notify_all();
    }

    struct DeferredMedia final {
        VideoOutlet& outlet;
        std::unique_lock<std::mutex>& lock;

        ~DeferredMedia() {
            if (lock.owns_lock()) { outlet.flush_deferred_media(lock); }
        }
    };

    static constexpr std::chrono::milliseconds kReleaseTimerSlice{5};
    void release_loop() {
        std::unique_lock lock(mutex_);
        while (!release_stop_) {
            if (delayed_.empty()) {
                // Idle until a frame is held (on_message notifies) or stop.
                release_cv_.wait(lock, [&] { return release_stop_ || !delayed_.empty(); });
                continue;
            }
            if (release_error_ || idr_dispatching_.load(std::memory_order_acquire)) {
                release_cv_.wait_for(lock, kReleaseTimerSlice);
                continue;
            }
            // Both the delay source and delivery can throw. Surface either
            // failure on the session thread just like a delivery error.
            try {
                const auto now = now_locked();
                const auto due = delayed_.front().content
                    + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                          front_hold_locked(delayed_.front()).hold);
                if (due > now) {
                    release_cv_.wait_for(lock, std::min<std::chrono::steady_clock::duration>(
                                                   due - now, kReleaseTimerSlice));
                    continue;
                }
                const DeferIdr defer{defer_idr_};
                if (auto released = release_due_locked(lock, now, "timer"); !released) {
                    release_error_ = released.error();
                }
            } catch (...) {
                if (!lock.owns_lock()) { lock.lock(); }
                release_error_ = Error{ErrorCode::internal};
                try {
                    defer_media("video_release_timer_error",
                                "{\"event\":\"video_release_timer_error\",\"reason\":\"exception\"}");
                } catch (...) {}
            }
            flush_deferred_media(lock);
            if (!lock.owns_lock()) { lock.lock(); }
        }
    }

    void clear_delayed_locked(const char* drop_reason) noexcept {
        const auto cadence = frame_cadence(profile_);
        for (std::size_t i = 0; i < delayed_.size(); ++i) { record_drop(drop_reason, cadence); }
        delayed_.clear();
        delayed_bytes_ = 0;
    }

    struct PendingAccessUnit final {
        std::uint64_t sequence{};
        std::uint64_t timestamp_ns{};
        bool idr{false};
        std::uint64_t stream_epoch{};
        std::optional<MappedStamp> mapping{};
        std::vector<std::uint8_t> payload{};
        std::optional<protocol::VideoProfile> profile{};
        std::chrono::steady_clock::time_point enqueued_at{};
        Freshness freshness{};
        bool decoder_start{};
    };

    enum class DrainOutcome : std::uint8_t {
        empty,
        still_held,
        overflowed,
        disconnected,
    };

    void reset_pending_state_locked() noexcept {
        pending_queue_.clear();
        pending_bytes_ = 0;
        resync_after_pending_epoch_.reset();
        hold_episode_started_at_ = {};
        hold_peak_bytes_ = 0;
        hold_episode_units_ = 0;
    }

    void clear_pending_locked(bool abandon_partial, const char* drop_reason) noexcept {
        const auto dropped_units = pending_queue_.size();
        const auto cadence = frame_cadence(profile_);
        reset_pending_state_locked();
        if (dropped_units > 0 && drop_reason != nullptr) {
            for (std::size_t i = 0; i < dropped_units; ++i) {
                record_drop(drop_reason, cadence);
            }
        }
        if (abandon_partial && dropped_units > 0 && producer_.has_value()) {
            producer_->abandon_partial_send();
        }
    }

    void enqueue_pending_locked(std::uint64_t sequence,
                                std::uint64_t timestamp_ns,
                                bool is_idr,
                                std::uint64_t stream_epoch,
                                std::optional<MappedStamp> mapping,
                                std::vector<std::uint8_t> payload,
                                const std::optional<protocol::VideoProfile>& profile,
                                std::chrono::steady_clock::time_point now,
                                const ipc::VideoBackpressureBudget& budget,
                                Freshness freshness, bool decoder_start) {
        const bool starting_hold = pending_queue_.empty();
        pending_bytes_ += payload.size();
        pending_queue_.push_back(PendingAccessUnit{
            sequence, timestamp_ns, is_idr, stream_epoch, mapping, std::move(payload), profile, now,
            freshness, decoder_start});
        ++hold_episode_units_;
        hold_peak_bytes_ = std::max(hold_peak_bytes_, pending_bytes_);
        if (starting_hold) {
            hold_episode_started_at_ = now;
            defer_media("video_backpressure_held",
                  ipc::video_backpressure_held_json(
                      pending_queue_.size(), pending_bytes_, 0, budget.max_bytes,
                      budget.max_age.count()));
        }
    }

    void note_au_sent_locked(bool is_idr,
                             std::uint64_t au_epoch,
                             std::chrono::steady_clock::time_point now,
                             std::optional<MappedStamp> mapping) {
        had_backpressure_ = false;
        replaced_consumer_ = false;
        armed_late_consumer_ = false;
        // A current-stream keyframe reached the consumer: a request deferred by
        // release_held() is obsolete (it would reopen a phantom waiting_idr
        // episode). Older-epoch AUs never credit the active stream's wait (#259).
        if (is_idr && au_epoch == stream_epoch_) {
            if (skip_reference_chain_) {
                // The send paths admit only self-configuring keys while gated.
                skip_reference_chain_ = false;
                recovery_deadline_.reset();
            }
            deferred_idr_reason_.reset();
            startup_idr_wait_ = false;
            if (idr_coordinator_.waiting()) {
                const auto recovered = idr_coordinator_.on_idr_delivered(now);
                if (recovered.recovered) {
                    defer_media({}, ipc::idr_recovered_json("producer", recovered.latency_ms,
                                                 recovered.episode_requests,
                                                 recovered.total_requests));
                }
            }
        }
        if (pacing_) { note_mapping_locked(mapping); }
        ++units_;
        if (!has_sent_report_ || units_ - last_sent_report_unit_ >= frame_cadence(profile_)) {
            has_sent_report_ = true;
            last_sent_report_unit_ = units_;
            defer_media("video_sent", "{\"event\":\"video_sent\",\"units\":" + std::to_string(units_) +
                                          pacing_json_locked() + "}");
            emit_drops(false);
        }
    }

    // Totals since start, the link lateness of the newest frame and the worst
    // since the last record, and the envelope's movement since it (re)started.
    [[nodiscard]] std::string pacing_json_locked() {
        if (!pacing_) { return {}; }
        const auto peak = pacing_->take_peak();
        const auto& stats = pacing_->stats();
        return ",\"paced\":" + std::to_string(stats.paced) +
               ",\"missed_slots\":" + std::to_string(missed_slots_) +
               ",\"pacing_resets\":" + std::to_string(stats.resets) +
               ",\"lateness_ms\":" + std::to_string(stats.lateness_ns / 1'000'000) +
               ",\"lateness_peak_ms\":" + std::to_string(peak / 1'000'000) +
               ",\"envelope_us\":" + std::to_string(stats.drift_ns / 1'000) +
               // No amount of steady post-reset mapping distinguishes a
               // video-only phone step from a path delay change without a
               // pre-reset comparison. Expose this separately from warmup.
               (basis_uncertain_ && !last_role_basis_
                    ? R"(,"av_role_offset_blocked":"no_prior_basis")" : "") +
               ",\"av_role_offset_ms\":" + role_offset_locked();
    }

    void invalidate_mapping_locked() {
        video_mapping_.broken = true;
        role_offset_ = "null";
    }

    void reset_mapping_locked() {
        ++mapping_epoch_;
        video_mapping_ = {};
        last_role_basis_.reset();
        basis_uncertain_ = audio_heard_ = false;
        invalidate_mapping_locked();
    }

    [[nodiscard]] bool audio_heard_locked() const {
        return audio_heard_ || !audio_started_source_ || audio_started_source_();
    }

    // #259: old or suspect AUs can still reach the decoder. They cannot
    // establish the reference for the current mapping or close a valid interval.
    void note_mapping_locked(std::optional<MappedStamp> mapping) {
        auto& m = video_mapping_;
        if (!mapping || mapping->epoch != mapping_epoch_
            || pacing_->continuity() == VideoContentClock::Continuity::suspect) {
            invalidate_mapping_locked();
            return;
        }
        const auto mapped = mapping->offset;
        const auto previous = std::exchange(m.last, mapped);
        // A broken interval is not summed: the phone's times are arbitrary, and
        // the next one starts from this frame's value.
        if (m.broken) { return; }
        if (m.count == 0) {
            // The range counts from the interval before's last frame.
            m.reference = previous.value_or(mapped);
            m.low = m.high = 0;
        }
        const auto value = static_cast<std::int64_t>(mapped - m.reference);
        m.low = std::min(m.low, value);
        m.high = std::max(m.high, value);
        // Withheld anyway; and within the bound no sum can overflow.
        if (value < -kMaxMappingMoveNs || value > kMaxMappingMoveNs) {
            m.broken = true;
            return;
        }
        m.sum += value;
        ++m.count;
    }

    // How much later (positive) media audio is stamped than video for equal
    // phone times, over the interval since the last video_sent: the mean of
    // (audio content - phone time) of its writes minus that of (stamp - phone
    // time) of its dispatched frames, i.e. what the signed pairs of that
    // interval assume. "null" when either mapping is suspect or restarted
    // (a VideoContentClock restart, a frame without a phone time, a new
    // session or generation, reset(); an audio gap, re-anchor or clear), moved
    // by more than kMaxMappingMoveNs in it (counted from the interval before's
    // last value: the envelope slewing after a step or re-anchor), or too
    // little was released or written. Starts the next interval.
    [[nodiscard]] std::string role_offset_locked() {
        const auto video = video_mapping_.mean();
        video_mapping_.sum = 0;
        video_mapping_.count = 0;
        video_mapping_.broken = false;
        const auto audio = audio_mapping_source_ ? audio_mapping_source_() : std::nullopt;
        audio_heard_ = audio_heard_locked() || audio.has_value();
        ++role_offset_reports_;
        role_offset_ = "null";
        if (video && audio && pacing_->continuity() != VideoContentClock::Continuity::suspect) {
            const auto basis = *audio - *video;
            // A video-only clock step invalidates the equal-phone-time
            // comparison. A return to the prior phase or a matching audio
            // shift lets both roles corroborate their prior relationship.
            if (!basis_uncertain_ || (last_role_basis_
                && static_cast<std::uint64_t>(basis - *last_role_basis_ + kBasisToleranceNs)
                    <= 2 * kBasisToleranceNs)) {
                last_role_basis_ = basis;
                basis_uncertain_ = false;
                role_offset_ = std::to_string(static_cast<std::int64_t>(basis) / 1'000'000);
            }
        }
        return role_offset_;
    }

    [[nodiscard]] bool handle_transport_error_locked(const Error& err, std::size_t extra_drops) {
        // Error erases errno; confirm either explicit supervisor retirement of
        // a borrowed connection (in-place consumer replacement / stop) or peer
        // hangup rather than hiding every I/O failure.
        if (!producer_.has_value()) {
            return false;
        }
        const bool retired = err.code() == ErrorCode::transport_closed && producer_->retired();
        if (!retired) {
            if (err.code() != ErrorCode::transport_io) {
                return false;
            }
            pollfd peer{producer_->native_handle(), 0, 0};
            int ready;
            do {
                ready = ::poll(&peer, 1, 0);
            } while (ready < 0 && errno == EINTR);
            if (ready <= 0 || (peer.revents & POLLHUP) == 0) {
                return false;
            }
        }
        const char* drop_reason = retired ? "consumer_replaced" : "consumer_disconnected";
        const std::size_t lost_units = pending_queue_.size() + extra_drops;
        reset_pending_state_locked();
        // Frames held for the playout delay go with the consumer, and so does
        // any IDR request deferred for it.
        clear_delayed_locked(drop_reason);
        deferred_idr_reason_.reset();
        last_released_.reset();
        producer_->close();
        producer_.reset();
        idr_coordinator_.reset();
        startup_idr_wait_ = false;
        had_backpressure_ = false;
        armed_late_consumer_ = false;
        producer_installed_at_.reset();
        const auto cadence = frame_cadence(profile_);
        for (std::size_t i = 0; i < lost_units; ++i) {
            record_drop(drop_reason, cadence);
        }
        return true;
    }

    [[nodiscard]] core::Result<void> overflow_backpressure_locked(
        std::unique_lock<std::mutex>& lock, std::size_t extra_drops) {
        const std::size_t dropped_units = pending_queue_.size() + extra_drops;
        reset_pending_state_locked();
        // Held frames are older than the recovery IDR this overflow requests:
        // drop them too rather than drip them out after it.
        clear_delayed_locked("backpressure");
        if (producer_.has_value()) {
            producer_->enter_waiting_idr_on_backpressure();
        }
        had_backpressure_ = true;
        const auto cadence = frame_cadence(profile_);
        for (std::size_t i = 0; i < dropped_units; ++i) {
            record_drop("backpressure", cadence);
        }
        if (auto idr = maybe_request_idr_locked(lock, "backpressure"); !idr) {
            return idr.error();
        }
        return {};
    }

    [[nodiscard]] core::Result<DrainOutcome> drain_pending_locked(
        std::unique_lock<std::mutex>& lock) {
        while (!pending_queue_.empty() && producer_.has_value()) {
            const auto now = now_locked();
            auto& front = pending_queue_.front();
            if (drop_late_video_locked(front.stream_epoch,
                                       front.freshness, front.decoder_start, front.profile)) {
                pending_bytes_ -= front.payload.size();
                pending_queue_.pop_front();
                if (pending_queue_.empty()) { reset_pending_state_locked(); }
                continue;
            }
            const auto budget =
                ipc::recommended_backpressure_budget(front.profile ? front.profile : profile_);
            if ((now - front.enqueued_at) >= budget.max_age) {
                if (auto overflow = overflow_backpressure_locked(lock, /*extra_drops=*/0);
                    !overflow) {
                    return overflow.error();
                }
                return DrainOutcome::overflowed;
            }
            const auto sent = producer_->try_send_access_unit(ipc::VideoSendRequest{
                front.sequence, front.timestamp_ns, front.idr, front.payload, front.profile,
                front.freshness ? front.freshness->budget_ns : 0U});
            if (!sent) {
                if (handle_transport_error_locked(sent.error(), /*extra_drops=*/0)) {
                    return DrainOutcome::disconnected;
                }
                return sent.error();
            }
            switch (sent.value()) {
            case ipc::TrySendStatus::would_block:
                return DrainOutcome::still_held;
            case ipc::TrySendStatus::dropped_waiting_idr:
                pending_bytes_ -= front.payload.size();
                pending_queue_.pop_front();
                record_drop("waiting_idr", frame_cadence(profile_));
                if (pending_queue_.empty()) {
                    resync_after_pending_epoch_.reset();
                    hold_episode_units_ = 0;
                    hold_peak_bytes_ = 0;
                    hold_episode_started_at_ = {};
                }
                break;
            case ipc::TrySendStatus::sent: {
                const bool was_idr = front.idr;
                const std::uint64_t front_epoch = front.stream_epoch;
                const auto mapping = front.mapping;
                pending_bytes_ -= front.payload.size();
                pending_queue_.pop_front();
                const bool resync_due =
                    resync_after_pending_epoch_.has_value() &&
                    *resync_after_pending_epoch_ == stream_epoch_;
                const bool credit_ok = !resync_due;
                note_au_sent_locked(was_idr && credit_ok, front_epoch, now, mapping);
                if (pending_queue_.empty()) {
                    const auto held_units = hold_episode_units_;
                    const auto held_bytes = hold_peak_bytes_;
                    const auto age_ms = std::max<std::int64_t>(
                        0, std::chrono::duration_cast<std::chrono::milliseconds>(
                               now - hold_episode_started_at_).count());
                    hold_episode_units_ = 0;
                    hold_peak_bytes_ = 0;
                    hold_episode_started_at_ = {};
                    defer_media("video_backpressure_released",
                          ipc::video_backpressure_released_json(
                              held_units, held_bytes, age_ms));
                    resync_after_pending_epoch_.reset();
                    if (resync_due && producer_.has_value()) {
                        producer_->abandon_partial_send();
                    }
                }
                break;
            }
            }
        }
        return DrainOutcome::empty;
    }

    [[nodiscard]] std::uint64_t frame_cadence(
        const std::optional<protocol::VideoProfile>& profile) const noexcept {
        if (profile && profile->fps > 0) {
            return static_cast<std::uint64_t>(profile->fps);
        }
        if (profile_ && profile_->fps > 0) {
            return static_cast<std::uint64_t>(profile_->fps);
        }
        return 30ULL;
    }

    void media(std::string_view kind, const std::string& line) {
        if (media_log_) {
            media_log_(kind, line);
        } else {
            log_(line);
        }
    }

    [[nodiscard]] static std::string video_ingress_json(std::uint64_t frame_id,
                                                        std::int64_t observed_ns,
                                                        const protocol::MessageView* timing) {
        char digits[24];
        std::string line;
        line.reserve(timing ? 224 : 80);
        line += "{\"event\":\"video_ingress\",\"frame\":";
        if (const auto [ptr, ec] = std::to_chars(digits, digits + sizeof(digits), frame_id);
            ec == std::errc{}) {
            line.append(digits, ptr);
        }
        line += ",\"observed_ns\":";
        if (const auto [ptr, ec] = std::to_chars(digits, digits + sizeof(digits), observed_ns);
            ec == std::errc{}) {
            line.append(digits, ptr);
        }
        if (timing) {
            const auto append = [&](std::string_view key, auto value) {
                line += key;
                const auto [ptr, ec] = std::to_chars(digits, digits + sizeof(digits), value);
                if (ec == std::errc{}) { line.append(digits, ptr); }
            };
            append(",\"peer_timestamp_us\":", timing->header.peer_timestamp_us);
            append(",\"message_sequence\":", timing->header.sequence);
            append(",\"dispatch_ns\":", timing->header.timestamp.count);
            append(",\"link_session\":", timing->link_session.value);
        }
        line += '}';
        return line;
    }

    void emit_ingress_summary() noexcept {
        if (!saw_video_payload_ || (emitted_ingress_summary_ && final_ingress_units_ == ingress_units_)) {
            return;
        }
        emitted_ingress_summary_ = true;
        final_ingress_units_ = ingress_units_;
        try {
            defer_media(std::string_view{},
                        "{\"event\":\"video_ingress_summary\",\"frames\":" +
                            std::to_string(ingress_units_) + "}");
        } catch (...) {}
    }

    void emit_drops(bool final) noexcept {
        const auto observations = units_ + dropped_;
        // The final cumulative record goes to the lifecycle sink once per count,
        // even when a periodic record with the same count went to the (lossy)
        // media sink and may have been dropped (#90 review P2).
        const auto exported = final ? final_observations_ : exported_observations_;
        if (observations == 0 || exported == observations) {
            return;
        }
        exported_observations_ = observations;
        if (final) { final_observations_ = observations; }
        try {
            defer_media(final ? std::string_view{} : "decode_stats",
                        "{\"event\":\"decode_stats\",\"frame_drops\":" + std::to_string(dropped_) + "}");
        } catch (...) {}
    }

    void record_drop(const char* reason, std::uint64_t cadence) noexcept {
        ++dropped_;
        if (!has_drop_report_ || dropped_ - last_drop_report_count_ >= cadence) {
            has_drop_report_ = true;
            last_drop_report_count_ = dropped_;
            try {
                defer_media("video_dropped", std::string{"{\"event\":\"video_dropped\",\"reason\":\""} +
                            reason + "\",\"count\":" + std::to_string(dropped_) + "}");
            } catch (...) {}
            emit_drops(false);
        }
    }

    [[nodiscard]] std::chrono::steady_clock::time_point now_locked() const {
        return idr_hooks_.clock ? idr_hooks_.clock() : std::chrono::steady_clock::now();
    }

    [[nodiscard]] bool projecting_locked() const {
        return idr_hooks_.projecting ? idr_hooks_.projecting() : false;
    }

    [[nodiscard]] bool has_idr_request_hook_locked() const noexcept {
        return static_cast<bool>(idr_hooks_.request_idr_with_mode) ||
               static_cast<bool>(idr_hooks_.request_idr);
    }

    void configure_buffer_locked(const protocol::VideoProfile& profile) {
        if (!producer_.has_value()) {
            return;
        }
        if (const auto sized = producer_->configure_send_buffer(profile); sized.has_value()) {
            defer_media({}, ipc::video_socket_buffer_json("producer", sized.value(), profile));
            if (sized.value().has_warning()) {
                defer_media({}, ipc::video_socket_buffer_warning_json("producer", sized.value(), profile));
            }
        }
    }

    [[nodiscard]] core::Result<void> maybe_request_idr_locked(
        std::unique_lock<std::mutex>& lock, std::string_view reason) {
        if (idr_dispatching_.load(std::memory_order_acquire) || !has_idr_request_hook_locked()) {
            return {};
        }
        const auto now = now_locked();
        begin_idr_wait_locked(now, reason);
        if (defer_idr_) {
            // release_held(): the session may be mid-send; service_pending()
            // dispatches the request on the session's own turn.
            deferred_idr_reason_ = std::string{reason};
            return {};
        }
        const auto dispatched = dispatch_idr_request_locked(lock, now, reason);
        if (!dispatched && dispatched.error().code() == ErrorCode::channel_focus_restore_failed) {
            return dispatched.error();
        }
        return {};
    }

    // The wait transition is logged before any request (#90 review 5), so a
    // producer stall where every request fails still opens an episode.
    void begin_idr_wait_locked(std::chrono::steady_clock::time_point now, std::string_view reason) {
        if (!idr_coordinator_.waiting()) {
            defer_media({}, ipc::idr_wait_started_json("producer", reason));
        }
        idr_coordinator_.begin_wait(now);
    }

    [[nodiscard]] core::Result<bool> dispatch_idr_request_locked(
        std::unique_lock<std::mutex>& lock,
        std::chrono::steady_clock::time_point now,
        std::string_view reason) {
        // Every reason comes through here. A request now could only restart
        // the phone's encoder, or its video, for a keyframe already here.
        if (recovery_deadline_ || keyframe_held_locked()) { return false; }
        const auto step = idr_coordinator_.try_request_step(now, projecting_locked());
        if (step == ipc::IdrRecoveryStep::none) {
            return false;
        }
        const bool use_transition = (step == ipc::IdrRecoveryStep::focus_transition);
        const auto hook_with_mode = idr_hooks_.request_idr_with_mode;
        const auto hook = idr_hooks_.request_idr;
        const auto ep_requests = idr_coordinator_.episode_requests();
        const auto tot_requests = idr_coordinator_.total_requests();
        idr_dispatching_.store(true, std::memory_order_release);
        flush_deferred_media(lock);
        if (lock.owns_lock()) { lock.unlock(); }
        const auto sent = [&]() {
            try {
                return hook_with_mode ? hook_with_mode(use_transition) : hook();
            } catch (...) {
                lock.lock();
                idr_dispatching_.store(false, std::memory_order_release);
                throw;
            }
        }();
        lock.lock();
        idr_dispatching_.store(false, std::memory_order_release);
        if (!sent) {
            if (sent.error().code() == ErrorCode::channel_focus_restore_failed) {
                // Phone may have received the preceding `native` focus notification;
                // preserve cooldown, request counts, and escalated_ state so native
                // is never replayed, and propagate the terminal failure.
                defer_media({}, ipc::idr_transition_failed_json("producer", "restore_focus", reason,
                                                     ep_requests, tot_requests,
                                                     to_string(sent.error().code())));
                return sent.error();
            }
            idr_coordinator_.note_request_failed(now);
            return sent.error();
        }
        defer_media({}, ipc::idr_requested_json("producer", reason));
        if (use_transition) {
            defer_media({}, ipc::idr_escalated_json("producer", ipc::idr_recovery_step_name(step), reason,
                                         ep_requests, tot_requests));
        }
        return true;
    }

    std::function<void(const std::string&)> log_;
    MediaLog media_log_;
    bool log_peer_timing_;
    IdrRecoveryHooks idr_hooks_{};
    ipc::IdrRecoveryCoordinator idr_coordinator_{};
    mutable std::mutex mutex_{};
    std::atomic<bool> idr_dispatching_{false};
    std::optional<ipc::VideoProducer> producer_{};
    std::optional<protocol::VideoProfile> profile_;
    std::optional<std::int32_t> session_;
    std::optional<std::uint64_t> generation_;
    bool av1_reduced_{}; // of the classified stream
    std::optional<protocol::VideoProfile> classified_profile_;
    std::optional<std::int32_t> classified_session_;
    std::optional<std::uint64_t> classified_generation_;
    bool had_producer_{};
    bool replaced_consumer_{};
    bool had_backpressure_{};
    bool armed_late_consumer_{};
    std::uint64_t dropped_before_consumer_{};
    std::optional<std::chrono::steady_clock::time_point> producer_installed_at_{};
    std::deque<PendingAccessUnit> pending_queue_{};
    std::chrono::nanoseconds delay_{0};
    std::chrono::milliseconds max_delay_{kMaxPresentationDelay};
    std::function<std::chrono::nanoseconds(core::Nanoseconds)> delay_source_{};
    struct ReleasedHold final {
        std::chrono::steady_clock::time_point content;
        std::chrono::nanoseconds hold;
    };
    std::optional<ReleasedHold> last_released_{};
    std::optional<VideoContentClock> pacing_{}; // absent: arrival pacing
    struct RoleMapping final {
        std::uint64_t reference{};       // the first value of the range
        std::int64_t sum{};              // of the interval's value - reference
        std::int64_t low{}, high{};      // range of value - reference
        std::uint32_t count{};
        bool broken{true};               // the first interval after a (re)start
        std::optional<std::uint64_t> last{}; // the newest value of a continued mapping

        [[nodiscard]] std::optional<std::uint64_t> mean() const {
            if (broken || count < kMinMappedFrames || high - low > kMaxMappingMoveNs) {
                return std::nullopt;
            }
            return reference + static_cast<std::uint64_t>(sum / count);
        }
    };
    static constexpr std::uint32_t kMinMappedFrames = 10;
    // A record interval over which the video mapping moved more is withheld
    // (#256; audio: AudioRenderWorker::kMaxMappedOffsetMoveNs): video_sent
    // comes every second of frames and the gate's 5 s windows take whole
    // records, so the one straddling each edge of a window misplaces at most
    // about a fifth of this there.
    static constexpr std::int64_t kMaxMappingMoveNs = 10'000'000;
    RoleMapping video_mapping_{};
    std::uint64_t mapping_epoch_{};
    static constexpr std::uint64_t kBasisToleranceNs = 30'000'000;
    std::optional<std::uint64_t> last_role_basis_{};
    bool basis_uncertain_{};
    bool audio_heard_{}; // audio played at a report of this stream
    std::uint64_t role_offset_reports_{};
    std::string role_offset_{"null"};
    std::function<std::optional<std::uint64_t>()> audio_mapping_source_{};
    std::function<std::optional<std::uint64_t>()> audio_mapping_peek_{};
    std::function<bool()> audio_started_source_{};
    std::function<std::optional<std::chrono::nanoseconds>(core::Nanoseconds)> audio_slot_source_{};
    std::optional<std::uint64_t> catchup_start_;
    std::optional<std::chrono::steady_clock::time_point> recovery_deadline_;
    std::optional<BurstSample> burst_sample_;
    std::optional<std::int64_t> last_paced_arrival_;
    bool retain_mapping_{};
    bool skip_reference_chain_{};
    // Streams (epochs) older than the current one whose chain an expiry retired.
    std::uint64_t retired_epoch_{};
    bool relock_from_key_{};
    bool freshness_unknown_{};
    std::uint64_t missed_slots_{0};
    std::uint64_t capped_holds_{0};
    static constexpr std::chrono::milliseconds kLateRelease{20};
    std::uint64_t late_releases_{0};
    bool defer_idr_{false};
    bool startup_idr_wait_{false};
    // The open start began with no consumer attached; install() re-anchors it.
    bool startup_without_consumer_{false};
    std::optional<std::chrono::steady_clock::time_point> last_checkpoint_{};
    LogBatch deferred_media_{};
    std::uint64_t next_log_ticket_{};
    std::atomic<std::uint64_t> log_turn_{};
    std::optional<Error> release_error_{};
    std::condition_variable release_cv_{};
    bool release_stop_{false};
    std::thread release_thread_{};
    std::optional<std::string> deferred_idr_reason_{};
    std::deque<DelayedMessage> delayed_{};
    std::size_t delayed_bytes_{0};
    std::size_t pending_bytes_{0};
    std::optional<std::uint64_t> resync_after_pending_epoch_{};
    std::uint64_t screen_epoch_floor_{};
    std::uint64_t stream_epoch_{1};
    std::optional<StreamKey> ingress_stream_{};
    std::chrono::steady_clock::time_point hold_episode_started_at_{};
    std::size_t hold_peak_bytes_{0};
    std::uint64_t hold_episode_units_{0};
    std::uint64_t sequence_{};
    std::shared_ptr<ReleaseLog> release_log_{};
    std::optional<ReleaseRecord> releasing_{};
    [[nodiscard]] static std::int64_t steady_ns(std::chrono::steady_clock::time_point at) noexcept {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(at.time_since_epoch()).count();
    }
    std::uint64_t units_{};
    std::uint64_t last_sent_report_unit_{};
    bool has_sent_report_{};
    std::uint64_t dropped_{};
    std::uint64_t last_drop_report_count_{};
    bool has_drop_report_{};
    std::uint64_t exported_observations_{};
    std::uint64_t final_observations_{};
    bool saw_video_payload_{};
    bool emitted_ingress_summary_{};
    std::uint64_t ingress_units_{};
    std::uint64_t final_ingress_units_{};
};

} // namespace aa::wired_receiver
