// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/protocol/AvSink.hpp>
#include <aa/protocol/Messages.hpp>
#include <aa/diagnostics/QueueRejection.hpp>
#include <aa/channels/AvObservation.hpp>

#include <algorithm>
#include <deque>
#include <functional>
#include <utility>

namespace aa::channels {

struct DeferredAvDelivery final {
    // The view is borrowed: submit MUST copy it before returning. Success only
    // accepts work; completion must be posted back to the owner thread later.
    // Neither callback may reenter the sink; invalidate must not throw.
    std::function<core::Result<void>(const protocol::MessageView&, AvDeliveryId)> submit;
    std::function<void(protocol::ChannelRole, std::uint64_t new_generation)> invalidate;
    // Read only immediately after submit fails with ipc_queue_full. Optional:
    // an uninstrumented downstream failure must remain unattributed.
    std::function<std::optional<diagnostics::QueueRejection>()> rejection{};
    // Observational only: must not throw, reenter the sink, or perform transport I/O.
    std::function<void(const AvObservation&)> observe{};
    // Credit window advertised as max_unacked: how many data messages may be
    // submitted and not yet completed at once. 1 is stop-and-wait.
    std::uint32_t window{1};
};

class AvSink final : public protocol::MessageSink {
public:
    using Send = std::function<core::Result<void>(std::vector<std::byte>)>;
    enum class UiConfigEvent {
        sent, peer_update, malformed_peer_update, peer_stopped_video, peer_session_unsupported
    };
    using AckObserver = void (*)(const AvObservation&);
    using UiConfigObserver = std::function<void(UiConfigEvent, const protocol::VideoUiConfig&)>;

    AvSink(protocol::ServiceDescriptor service, protocol::MessageSink& raw, Send send,
           std::uint32_t max_unacked = 1)
        : service_(std::move(service)), raw_(&raw),
          raw_window_(std::max<std::uint32_t>(1, max_unacked)), send_(std::move(send)) {}

    AvSink(protocol::ServiceDescriptor service, DeferredAvDelivery delivery, Send send)
        : service_(std::move(service)), deferred_(std::move(delivery)), send_(std::move(send)) {}

    // A session-owned counter must outlive this sink and never be reset. Sharing
    // it across replacement sinks prevents a retired sink's IDs being reused.
    AvSink(protocol::ServiceDescriptor service, DeferredAvDelivery delivery, Send send,
           std::uint64_t& generation_counter)
        : AvSink(std::move(service), std::move(delivery), std::move(send)) {
        generation_counter_ = &generation_counter;
        generation_ = generation_counter;
    }

    [[nodiscard]] core::Result<void> on_message(const protocol::MessageView& message) override;
    // Owner-thread only, after submit returns. Stale/duplicate IDs are ignored,
    // including stale failures; the production owner must latch worker failures
    // independently even when their delivery has already been invalidated.
    [[nodiscard]] core::Result<void> complete_av_delivery(AvDeliveryId id, core::Result<void> result);
    void reset() noexcept;
    void set_on_video_start(std::function<core::Result<void>()> callback) {
        on_video_start_ = std::move(callback);
    }
    void set_ack_observer(AckObserver observer) noexcept { ack_observer_ = observer; }
    void set_ui_config_observer(UiConfigObserver observer) { ui_config_observer_ = std::move(observer); }
    [[nodiscard]] core::Result<void> request_content_margins(config::ScreenInsets);
    // Apply now (#221): one UpdateUiConfig with only the content and stable
    // content insets (no margins, never a theme). The phone merges fields.
    [[nodiscard]] core::Result<void> request_live_insets(config::ScreenInsets content, config::ScreenInsets stable);
    // Test-only live pane (#335): a right-aligned pane of 1/pane_divisor of
    // the width. Never carries ui_theme (#343).
    [[nodiscard]] core::Result<void> request_ui_config(unsigned pane_divisor);
    void observe_receive(bool entering) const;
    [[nodiscard]] bool input_focus_allowed() const noexcept;
    [[nodiscard]] bool video_projecting() const noexcept;
    [[nodiscard]] bool media_started() const noexcept { return session_.has_value(); }
    [[nodiscard]] std::optional<protocol::VideoProfile> selected_profile() const noexcept {
        return selected_profile_;
    }
    [[nodiscard]] core::Result<void> set_screen_visible(bool visible, bool notify);
    [[nodiscard]] core::Result<void> request_video_idr(bool focus_transition = false);
    [[nodiscard]] std::optional<std::uint64_t> peer_timestamp() const noexcept { return peer_timestamp_; }
    [[nodiscard]] std::optional<diagnostics::QueueRejection> last_queue_rejection() const noexcept {
        return last_queue_rejection_;
    }

private:
    [[nodiscard]] std::uint32_t window() const noexcept {
        return deferred_ ? std::max<std::uint32_t>(1, deferred_->window) : raw_window_;
    }
    enum class AckFor : std::uint16_t { data = 0, codec_config = 1 };
    void observe(AvCreditEvent event, std::optional<ErrorCode> error = {},
                 std::uint32_t count = 0, AckObserver ack = nullptr) const;
    [[nodiscard]] core::Result<void> send_ack(std::int32_t session, AckFor for_message);
    void invalidate_delivery() noexcept;
    [[nodiscard]] core::Result<void> send(core::Result<std::vector<std::byte>> payload);
    [[nodiscard]] core::Result<void> setup(std::span<const std::byte> payload);
    [[nodiscard]] core::Result<void> start(std::span<const std::byte> payload);
    [[nodiscard]] core::Result<void> codec_config(std::span<const std::byte> payload);
    [[nodiscard]] core::Result<void> data(const protocol::MessageView& message);
    [[nodiscard]] core::Result<void> focus(std::span<const std::byte> payload);

    protocol::ServiceDescriptor service_;
    protocol::MessageSink* raw_{};
    std::uint32_t raw_window_{1};
    std::optional<DeferredAvDelivery> deferred_;
    Send send_;
    std::function<core::Result<void>()> on_video_start_;
    UiConfigObserver ui_config_observer_;
    AckObserver ack_observer_{};
    std::optional<protocol::VideoUiConfig> last_ui_config_;
    std::uint64_t generation_{};
    std::uint64_t* generation_counter_{};
    std::uint64_t delivery_sequence_{};
    struct PendingDelivery final {
        AvDeliveryId id;
        AvObservation observation;
    };
    // Submitted, not yet completed deliveries, oldest first; at most the
    // credit window (DeferredAvDelivery::window, 1 without deferral).
    std::deque<PendingDelivery> pending_;
    AvObservation current_observation_{};
    std::optional<diagnostics::QueueRejection> last_queue_rejection_;
    std::vector<std::uint32_t> announced_;
    std::optional<protocol::VideoProfile> selected_profile_;
    bool ready_{};
    std::optional<std::int32_t> session_;
    std::optional<std::uint64_t> peer_timestamp_;
    std::vector<std::byte> codec_cache_;
    bool staged_credit_{};
    bool screen_visible_{true};
    protocol::VideoFocusMode focus_{protocol::VideoFocusMode::projected};
};

} // namespace aa::channels
