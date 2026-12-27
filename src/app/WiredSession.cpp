// SPDX-License-Identifier: GPL-3.0-or-later
#include <aa/app/WiredSession.hpp>
#include <aa/config/VideoProfiles.hpp>
#include <aa/core/Deadline.hpp>
#include <aa/ipc/TestVideoUiConfig.hpp>

#include <aa/protocol/InputReport.hpp>

#include <algorithm>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace aa::app {
namespace {

constexpr Error not_configured() { return Error{ErrorCode::channel_not_registered}; }
constexpr Error bad_argument() { return Error{ErrorCode::invalid_argument}; }

} // namespace

// Receiver-side forwarding of one normalized input event (task 26's
// InputChannelTarget seam). The payload reuses the project's bounded input
// record codec (ipc::encode_input_record); it is framed on the negotiated input
// service channel and sent over the session transport.
class WiredSession::InputForwarder final : public input::InputChannelTarget {
  public:
    explicit InputForwarder(WiredSession &owner) noexcept : owner_(owner) {}
    core::Result<void> on_normalized(const input::NormalizedInput &event) override {
        return owner_.forward_input(event);
    }

  private:
    WiredSession &owner_;
};

WiredSession::WiredSession(WiredSessionDeps deps, WiredSessionConfig config)
    : deps_(deps), config_(std::move(config)),
      lifecycle_(config_.lifecycle, deps_.clock, deps_.trust, nullptr),
      session_id_(config_.session), last_state_(lifecycle_.state()) {
    if (config_.input_enabled) {
        input_forwarder_ = std::make_unique<InputForwarder>(*this);
        input_service_.emplace(config_.input, *input_forwarder_);
    }
}

WiredSession::~WiredSession() {
    if (config_.content_margins) config_.content_margins->end();
    reset_owned_av();
}

// ---------------------------------------------------------------------------
// Session / trust delegation. No approval happens here: the store decides.
// ---------------------------------------------------------------------------

core::Result<void> WiredSession::apply(session::Event event) {
    auto outcome = lifecycle_.apply(event);
    // Recovery telemetry resolves BEFORE the state-change record: an event that
    // both ends a recovery attempt and moves the state (a failed reconnect)
    // must produce exactly one terminal recovery record, not one per hook.
    note_recovery(event, outcome);
    note_state();
    return outcome;
}

core::Result<void> WiredSession::phone_discovered(const trust::PhoneIdentity &identity) {
    auto outcome = lifecycle_.phone_discovered(identity);
    if (outcome.has_value()) {
        // Remember the ADMITTED identity for recovery-telemetry attribution
        // (item 3): a rejected discovery never re-labels the admitted phone.
        last_identity_key_ = identity.key;
    }
    note_state(identity.key);
    return outcome;
}

core::Result<void> WiredSession::fail(Error reason) {
    auto outcome = lifecycle_.fail(reason);
    note_state();
    return outcome;
}

void WiredSession::tick() {
    lifecycle_.tick();
    // Deadline expiry is an owner-thread transition like any other: surface the
    // state change and resolve any open recovery as terminal failed (item 1).
    note_state();
}

void WiredSession::request_stop() noexcept { lifecycle_.request_stop(); }

bool WiredSession::send_goodbye() {
    // Never interleave a control frame with a partial encrypted write.
    if (!authenticated() || outbound_in_progress() || token().stop_requested()) return false;
    auto encoded = protocol::encode(protocol::ByeByeRequest{protocol::ByeByeReason::user_selection});
    if (!encoded) return false;
    sending_goodbye_ = true;
    const auto sent = send_frames(std::move(encoded).value(), true);
    sending_goodbye_ = false;
    return sent.has_value();
}

core::Deadline WiredSession::io_deadline(bool writing) const noexcept {
    auto until = writing ? core::Deadline::Clock::now() + core::kDefaultSendBudget
                         : core::Deadline::Clock::time_point::max();
    if (sending_goodbye_) until = std::min(until, core::Deadline::Clock::now() + std::chrono::milliseconds{150});
    if (const auto left = lifecycle_.remaining_budget()) {
        until = std::min(until, core::Deadline::Clock::now() +
                                   std::chrono::nanoseconds{left->count});
    }
    return {until, token()};
}

Error WiredSession::io_error(Error reason, const core::Deadline &deadline) {
    tick();
    if (failure()) {
        return *failure();
    }
    if (auto checked = deadline.check(); !checked) {
        return checked.error();
    }
    return reason;
}

core::Result<void> WiredSession::send_frame(std::span<const std::byte> frame) {
    if (transport_ == nullptr) {
        return Error{ErrorCode::transport_unavailable};
    }
    if (peer_silent_) {
        return Error{ErrorCode::transport_peer_silent};
    }
    const auto deadline = io_deadline(true);
    if (auto checked = deadline.check(); !checked) {
        return io_error(checked.error(), deadline);
    }
    core::DeadlineCancellation bounded{deadline};
    const IoScope restore_io(*this);
    if (auto opened = open_io(deadline.until, bounded.token()); !opened) {
        return io_error(opened.error(), deadline);
    }
    if (pending_send_error_for_test_) {
        const auto injected = *pending_send_error_for_test_;
        pending_send_error_for_test_.reset();
        return io_error(injected, deadline);
    }
    if (auto sent = transport_->send(frame); !sent) {
        peer_silent_ = sent.error().code() == ErrorCode::transport_peer_silent;
        return io_error(sent.error(), deadline);
    }
    if (auto checked = deadline.check(); !checked) {
        return io_error(checked.error(), deadline);
    }
    return {};
}

void WiredSession::attach_transport(transport::Transport *transport) noexcept {
    transport_ = transport;
    lifecycle_.attach_transport(transport);
    reset_link();
}

// Per-link lifecycle (finding P1-B): a fresh transport is a fresh link (the
// lifecycle never reuses a retired handle), so every byte of the previous wire
// stream, all negotiated channel-open state and the previous link's cipher are
// dropped. Reusing the retired link's cipher would let stale negotiated keys
// authenticate or seal on the new link without any handshake; sealing stays
// impossible until attach_cipher() binds a fresh cipher and its handshake
// completes (channels::Negotiator::reset() contract).
void WiredSession::reset_link() noexcept {
    if (config_.content_margins) config_.content_margins->end();
    ++link_epoch_;
    link_advertised_.reset();
    if (live_insets_queued_) settle_live_insets(live_insets_queued_->id, false);
    if (live_insets_sent_) settle_live_insets(live_insets_sent_->id, false);
    live_insets_queued_.reset();
    live_insets_sent_.reset();
    pending_video_idr_.reset();
    pending_send_error_for_test_.reset();
    ping_due_.reset();
    ping_waiting_.reset();
    peer_silent_ = false;
    reset_owned_av();
    parser_ = transport::FrameStreamParser{};
    reassembler_ = transport::MessageReassembler{};
    if (negotiator_.has_value()) {
        negotiator_->reset();
    }
    auth_phase_ = AuthPhase::awaiting_version;
    ssl_active_ = false;
    cipher_.reset();
    sequence_ = 0;
    channel_opens_ = 0;
    sent_touch_ = false;
    sent_keys_.clear();
    reset_navigation_link();
    unhandled_controls_ = 0;
    channel_closes_ = 0;
    last_reject_.reset();
    last_queue_rejection_.reset();
    version_responses_ = 0;
    pings_answered_ = 0;
    encapsulated_ssls_ = 0;
    auth_completes_ = 0;
}

void WiredSession::attach_cipher(std::unique_ptr<transport::HandshakingCipher> cipher) noexcept {
    reset_owned_av();
    cipher_ = std::move(cipher);
    // P1-C: the same negotiated cipher opens inbound E=1 records. Bind it into
    // the reassembler at every cipher attach (initial link and each reconnect);
    // inbound encrypted frames still fail closed until the handshake completes
    // (the reassembler requires an active cipher).
    reassembler_ = transport::MessageReassembler{cipher_.get()};
}

// ---------------------------------------------------------------------------
// Channel services.
// ---------------------------------------------------------------------------

core::Result<void> WiredSession::configure(std::vector<protocol::ServiceDescriptor> services) {
    if (negotiator_.has_value()) {
        return bad_argument();
    }
    auto support = channels::SupportConfiguration::create(std::move(services));
    if (!support) {
        return support.error();
    }
    descriptors_ = support.value().services();
    negotiator_.emplace(std::move(support).value(), registry_);
    // Register any sinks supplied before the descriptors were known.
    for (auto &[role, sink] : sinks_) {
        if (auto registered = registry_.register_sink(role, *sink); !registered) {
            return registered.error();
        }
    }
    return {};
}

core::Result<void> WiredSession::register_sink(protocol::ChannelRole role,
                                               protocol::MessageSink &sink) {
    if (sinks_.contains(role)) {
        return bad_argument();
    }
    sinks_.emplace(role, &sink);
    if (negotiator_.has_value()) {
        return registry_.register_sink(role, sink);
    }
    return {};
}

core::Result<void> WiredSession::register_av_sink(protocol::ChannelRole role,
                                                  protocol::MessageSink &raw_sink,
                                                  std::uint32_t max_unacked) {
    if (!negotiator_ || sinks_.contains(role)) { return bad_argument(); }
    switch (role) {
    case protocol::ChannelRole::video:
    case protocol::ChannelRole::media_audio:
    case protocol::ChannelRole::guidance_audio:
    case protocol::ChannelRole::system_audio:
    case protocol::ChannelRole::speech_audio: break;
    default: return Error{ErrorCode::protocol_unsupported_channel};
    }
    const auto service = std::find_if(descriptors_.begin(), descriptors_.end(),
        [role](const auto &descriptor) { return descriptor.role == role; });
    if (service == descriptors_.end()) { return not_configured(); }
    auto wrapper = std::make_unique<channels::AvSink>(*service, raw_sink,
        [this, role](std::vector<std::byte> payload) {
            return send_channel_payload(role, std::move(payload));
        }, max_unacked);
    wrapper->set_ack_observer(config_.on_av_ack);
    if (role == protocol::ChannelRole::video) {
        wrapper->set_on_video_start(config_.on_video_start);
        observe_ui_config(*wrapper);
    }
    if (auto registered = registry_.register_sink(role, *wrapper); !registered) {
        return registered.error();
    }
    sinks_.emplace(role, wrapper.get());
    av_sinks_.emplace(role, std::move(wrapper));
    return {};
}

core::Result<void> WiredSession::register_deferred_av_sink(protocol::ChannelRole role,
                                                           channels::DeferredAvDelivery delivery) {
    if (!negotiator_ || sinks_.contains(role) || !delivery.submit) { return bad_argument(); }
    switch (role) {
    case protocol::ChannelRole::video:
    case protocol::ChannelRole::media_audio:
    case protocol::ChannelRole::guidance_audio:
    case protocol::ChannelRole::system_audio:
    case protocol::ChannelRole::speech_audio: break;
    default: return Error{ErrorCode::protocol_unsupported_channel};
    }
    const auto service = std::find_if(descriptors_.begin(), descriptors_.end(),
        [role](const auto &descriptor) { return descriptor.role == role; });
    if (service == descriptors_.end()) { return not_configured(); }
    auto wrapper = std::make_unique<channels::AvSink>(*service, std::move(delivery),
        [this, role](std::vector<std::byte> payload) {
            return send_channel_payload(role, std::move(payload));
        }, av_generation_);
    wrapper->set_ack_observer(config_.on_av_ack);
    if (role == protocol::ChannelRole::video) {
        wrapper->set_on_video_start(config_.on_video_start);
        observe_ui_config(*wrapper);
    }
    if (auto registered = registry_.register_sink(role, *wrapper); !registered) {
        return registered.error();
    }
    sinks_.emplace(role, wrapper.get());
    av_sinks_.emplace(role, std::move(wrapper));
    return {};
}

core::Result<void> WiredSession::complete_av_delivery(channels::AvDeliveryId id,
                                                      core::Result<void> result) {
    const auto sink = av_sinks_.find(id.role);
    if (sink == av_sinks_.end()) { return {}; }
    return sink->second->complete_av_delivery(id, result);
}

void WiredSession::observe_ui_config(channels::AvSink& sink) {
    using Event = channels::AvSink::UiConfigEvent;
    if (auto* margins = config_.content_margins) {
        sink.set_ui_config_observer([this, margins](Event event, const protocol::VideoUiConfig& update) {
            if (event == Event::peer_update) note_ui_echo(update);
            if (event == Event::peer_update && update.margins) {
                margins->acknowledge(*update.margins, config::ContentMargins::Clock::now());
            } else if (event == Event::peer_stopped_video) {
                margins->select(std::nullopt);
            }
        });
    } else {
        sink.set_ui_config_observer([this, external = config_.on_video_ui_config](
                                        Event event, const protocol::VideoUiConfig& update) {
            if (event == Event::peer_update) note_ui_echo(update);
            if (external) external(event, update);
        });
    }
}

void WiredSession::settle_live_insets(std::uint32_t id, bool applied) {
    // Bounded: the supervisor keeps one request in flight.
    if (live_insets_results_.size() >= 8) live_insets_results_.erase(live_insets_results_.begin());
    live_insets_results_.push_back({id, applied});
}

bool WiredSession::set_discovery_insets(std::uint32_t id, const config::ScreenInsets& content,
                                        const config::ScreenInsets& stable) {
    if (config_.content_margins) return false;
    for (const auto& service : descriptors_) {
        const auto* video = std::get_if<protocol::VideoConfiguration>(&service.configuration);
        if (video == nullptr) continue;
        auto screen = video->screen;
        screen.content_insets = content;
        screen.stable_content_insets = stable;
        if (!config::invalid_offered_screen(screen, config::offer_extents(video->profiles)).empty()) return false;
        discovery_insets_ = DiscoveryInsets{id, content, stable};
        return true;
    }
    return false;
}

void WiredSession::queue_live_insets(const config::LiveInsetsRequest& request) {
    if (live_insets_queued_) settle_live_insets(live_insets_queued_->id, false);
    if (live_insets_sent_) settle_live_insets(live_insets_sent_->id, false);
    live_insets_sent_.reset();
    live_insets_queued_ = request;
}

std::optional<WiredSession::LiveInsetsResult> WiredSession::take_live_insets_result(
    std::chrono::steady_clock::time_point now) {
    if (live_insets_sent_ && now >= live_insets_deadline_) {
        settle_live_insets(live_insets_sent_->id, false);
        live_insets_sent_.reset();
    }
    if (live_insets_results_.empty()) return std::nullopt;
    const auto front = live_insets_results_.front();
    live_insets_results_.erase(live_insets_results_.begin());
    return front;
}

void WiredSession::note_ui_echo(const protocol::VideoUiConfig& echo) {
    // The echo is the phone's whole current UiConfig; absent insets are zero.
    if (!live_insets_sent_) return;
    if (echo.content_insets.value_or(config::ScreenInsets{}) == live_insets_sent_->content &&
        echo.stable_content_insets.value_or(config::ScreenInsets{}) == live_insets_sent_->stable) {
        settle_live_insets(live_insets_sent_->id, true);
        live_insets_sent_.reset();
    }
}

void WiredSession::service_live_insets(channels::AvSink& sink) {
    if (!live_insets_queued_) return;
    // Move the request straight into the member (no local copy whose address
    // GCC 13 -O3 then flags as dangling-pointer at the assignment).
    live_insets_sent_ = std::exchange(live_insets_queued_, std::nullopt);
    // Re-check right before sending (review of #356): the phone may have
    // switched streams since the supervisor checked these insets.
    const auto selected = sink.selected_profile();
    bool valid = selected && sink.media_started() &&
                 config::ScreenExtent{selected->width, selected->height} == live_insets_sent_->stream;
    if (valid && config_.content_margins) {
        valid = config_.content_margins
                    ->live_insets_problem(live_insets_sent_->stream, live_insets_sent_->content,
                                          live_insets_sent_->stable)
                    .empty();
    }
    if (!valid || !sink.request_live_insets(live_insets_sent_->content, live_insets_sent_->stable)) {
        settle_live_insets(live_insets_sent_->id, false);
        live_insets_sent_.reset();
        return;
    }
    live_insets_deadline_ = std::chrono::steady_clock::now() + kLiveInsetsTimeout;
}

void WiredSession::service_content_margins() {
    if (outbound_in_progress()) return;
    const auto video = av_sinks_.find(protocol::ChannelRole::video);
    if (video == av_sinks_.end()) return;
    auto* margins = config_.content_margins;
    if (margins) {
        // The running stream first, so live insets are checked against the
        // margins in effect on it (#359).
        const auto profile = video->second->media_started() ? video->second->selected_profile() : std::nullopt;
        margins->select(profile ? std::optional{config::ScreenExtent{profile->width, profile->height}}
                                : std::nullopt);
    }
    service_live_insets(*video->second);
    if (!margins) return;
    if (const auto update = margins->take(config::ContentMargins::Clock::now())) {
        if (!video->second->request_content_margins(*update)) margins->sent_failed();
    }
}

void WiredSession::reset_owned_av() noexcept {
    for (auto &[role, sink] : av_sinks_) { sink->reset(); }
}

namespace {

// Lists the touchscreen (#431), in the pixels of the first offered profile:
// the phone picks a profile only after discovery, and one display has one
// touchscreen. Then, if `offer` agrees, driving status beside it.
void list_touchscreen(protocol::ServiceDiscoveryResponse& discovery, const std::function<bool()>& offer) {
    const auto find = [&discovery]<typename T>(std::type_identity<T>) -> T* {
        for (auto& service : discovery.services) {
            if (auto* found = std::get_if<T>(&service.configuration)) { return found; }
        }
        return nullptr;
    };
    const auto* video = find(std::type_identity<protocol::VideoConfiguration>{});
    auto* input = find(std::type_identity<protocol::ButtonConfiguration>{});
    if (video == nullptr || video->profiles.empty() || input == nullptr) { return; }
    input->touchscreen = protocol::TouchscreenSize{video->profiles.front().width, video->profiles.front().height};
    auto* sensors = find(std::type_identity<protocol::SensorConfiguration>{});
    if (sensors == nullptr || sensors->kinds.empty() || !offer || !offer()) { return; }
    auto& kinds = sensors->kinds;
    constexpr auto status = protocol::SensorKind::driving_status;
    // The caller's own list may already have it.
    if (std::ranges::find(kinds, status) == kinds.end()) { kinds.insert(kinds.begin() + 1, status); }
}

} // namespace

core::Result<std::size_t> WiredSession::announce_services() {
    if (!negotiator_.has_value()) {
        return not_configured();
    }
    reset_owned_av();
    if (!config_.content_margins && !link_advertised_ && before_discovery_) before_discovery_();
    auto discovery = negotiator_->start();
    list_touchscreen(discovery, driving_status_offer_);
    for (auto& service : discovery.services) {
        if (auto* sensors = std::get_if<protocol::SensorConfiguration>(&service.configuration);
            sensors && location_offer_ && location_offer_()) {
            sensors->kinds.push_back(protocol::SensorKind::location);
        }
    }
    if (config_.content_margins) {
        for (auto& service : discovery.services) {
            if (auto* video = std::get_if<protocol::VideoConfiguration>(&service.configuration)) {
                const auto screen = config_.content_margins->begin(config::offer_extents(video->profiles)); if (!screen) { return Error{ErrorCode::channel_caps_unsupported}; } // fail closed: small pane
                video->screen = *screen; if (config_.on_screen_advertised) { config_.on_screen_advertised(video->screen); } break;
            }
        }
    } else if (link_advertised_ || discovery_insets_) {
        // #361: this link advertises the latest live insets it was given,
        // frozen after its first response: a repeat discovery on the same
        // link re-sends that screen (#367 round 3, as ContentMargins does).
        const auto content = link_advertised_ ? link_advertised_->content : discovery_insets_->content;
        const auto stable = link_advertised_ ? link_advertised_->stable : discovery_insets_->stable;
        for (auto& service : discovery.services) {
            if (auto* video = std::get_if<protocol::VideoConfiguration>(&service.configuration)) {
                video->screen.content_insets = content;
                video->screen.stable_content_insets = stable;
                break;
            }
        }
    }
    std::optional<AdvertisedInsets> carried;
    for (const auto& service : discovery.services) {
        if (const auto* video = std::get_if<protocol::VideoConfiguration>(&service.configuration)) {
            carried = AdvertisedInsets{video->screen.content_insets, video->screen.stable_content_insets};
            break;
        }
    }
    auto sent = send_payload(discovery);
    if (sent && !config_.content_margins && !link_advertised_) link_advertised_ = carried;
    return sent;
}

core::Result<std::size_t> WiredSession::send_version_request(std::uint16_t major,
                                                             std::uint16_t minor) {
    auto payload = protocol::encode(protocol::VersionRequest{major, minor});
    if (!payload) {
        return payload.error();
    }
    transport::Message message{std::uint8_t{0}, transport::MessageKind::specific,
                               std::move(payload).value()};
    const OutboundScope outbound(*this);
    auto frames = transport::encode_message(message, transport::Encryption::plain, nullptr);
    if (!frames) {
        return frames.error();
    }
    if (transport_ == nullptr) {
        return Error{ErrorCode::transport_unavailable};
    }
    std::size_t sent = 0;
    for (const auto &frame : frames.value()) {
        if (auto outcome = send_frame(frame); !outcome) {
            return outcome.error();
        }
        ++sent;
    }
    return sent;
}

// ---------------------------------------------------------------------------
// Media pump.
// ---------------------------------------------------------------------------

void WiredSession::interrupt_receive(Error error) noexcept {
    if (!active_receive_ || receive_error_) return;
    receive_error_ = error;
    active_receive_->request_stop();
}

core::Result<bool> WiredSession::poll_transport() {
    return poll_transport_impl(std::nullopt);
}

core::Result<bool> WiredSession::poll_transport(core::Deadline::Clock::time_point until) {
    return poll_transport_impl(until);
}

core::Result<bool> WiredSession::poll_transport_impl(
    std::optional<core::Deadline::Clock::time_point> until) {
    if (auto pending = service_pending_video_idr(); !pending) { return pending.error(); }
    last_reject_.reset();
    last_queue_rejection_.reset();
    if (transport_ == nullptr) {
        return Error{ErrorCode::transport_unavailable};
    }
    if (peer_silent_) {
        return Error{ErrorCode::transport_peer_silent};
    }
    if (auto pinged = service_ping(); !pinged) { return pinged.error(); }
    const auto deadline = io_deadline();
    if (auto checked = deadline.check(); !checked) {
        return io_error(checked.error(), deadline);
    }
    core::DeadlineCancellation bounded{deadline};
    const IoScope restore_io(*this);
    if (auto opened = open_io(deadline.until, bounded.token()); !opened) {
        return io_error(opened.error(), deadline);
    }
    for (const auto& [role, sink] : av_sinks_) { (void)role; sink->observe_receive(true); }
    auto frame = [&]() -> core::Result<std::optional<std::vector<std::byte>>> {
        active_receive_ = &bounded;
        struct Reset {
            core::DeadlineCancellation*& active;
            ~Reset() { active = nullptr; }
        } reset{active_receive_};
        if (until) { return transport_->poll_receive(std::min(*until, deadline.until)); }
        if (ping_due_) {
            // As receive(), but back in time for the next ping. The last millisecond is left
            // out because a USB transfer cannot be that short.
            const auto due = std::min(*ping_due_, deadline.until);
            for (;;) {
                auto polled = transport_->poll_receive(due);
                if (!polled || polled.value() ||
                    due - core::Deadline::Clock::now() < std::chrono::milliseconds{1}) { return polled; }
            }
        }
        auto received = transport_->receive();
        if (!received) { return received.error(); }
        return std::optional{std::move(received).value()};
    }();
    for (const auto& [role, sink] : av_sinks_) { (void)role; sink->observe_receive(false); }
    if (const auto error = std::exchange(receive_error_, std::nullopt)) {
        return io_error(*error, deadline);
    }
    if (!frame) {
        return io_error(frame.error(), deadline);
    }
    if (auto checked = deadline.check(); !checked) {
        return io_error(checked.error(), deadline);
    }
    if (!frame.value()) { return false; }
    auto chunks = parser_.feed(*frame.value());
    if (!chunks) {
        return chunks.error();
    }
    bool routed = false;
    for (const auto &chunk : chunks.value()) {
        auto message = reassembler_.push(chunk);
        if (!message) {
            if (message.error().code() == ErrorCode::transport_plaintext_after_tls) {
                // Terminal protocol violation; fail() emits the distinct error
                // code and its lifecycle cleanup closes the transport once.
                (void)fail(message.error());
            }
            return message.error();
        }
        if (message.value().has_value()) {
            if (auto handled = route(*message.value()); !handled) {
                return handled.error();
            }
            routed = true;
            if (token().stop_requested()) { break; }
        }
    }
    return routed;
}

core::Result<void> WiredSession::service_ping() {
    if (!authenticated() || (state() != session::State::active && state() != session::State::degraded)) { return {}; }
    const auto now = core::Deadline::Clock::now();
    if (!ping_due_) {
        // A link that cannot watch for silence (Wi-Fi watches TCP instead) gets no pings.
        if (!transport_->set_peer_silence_limit(std::nullopt)) { return {}; }
        ping_due_ = now; // at once: a phone that dies before its first answer goes unnoticed
    }
    if (now < *ping_due_ || outbound_in_progress()) { return {}; }
    ping_due_ = now + kPingInterval;
    if (!ping_waiting_) { ping_waiting_ = now; }
    auto payload = protocol::encode(protocol::PingRequest{
        std::chrono::duration_cast<std::chrono::microseconds>(now.time_since_epoch()).count(), false, {}});
    if (!payload) { return payload.error(); }
    if (auto sent = send_frames(std::move(payload).value(), true); !sent) { return sent.error(); }
    return {};
}

void WiredSession::note_ping_answer() noexcept {
    if (!ping_waiting_) { return; }
    const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(
        core::Deadline::Clock::now() - *std::exchange(ping_waiting_, std::nullopt));
    slowest_ping_ = std::max(slowest_ping_.value_or(took), took);
    // Only now does silence prove anything: this phone does answer.
    (void)transport_->set_peer_silence_limit(kPeerSilenceLimit);
}

core::Result<void> WiredSession::route(const transport::Message &message) {
    if (message.channel == 0) {
        return handle_control(message.payload);
    }
    if (!authenticated()) {
        return Error{ErrorCode::transport_unauthorized_peer};
    }
    if (!negotiator_.has_value()) {
        const auto id = message.payload.size() >= 2
            ? std::optional<std::uint16_t>{static_cast<std::uint16_t>(
                (static_cast<std::uint16_t>(message.payload[0]) << 8U) |
                static_cast<std::uint16_t>(message.payload[1]))} : std::nullopt;
        last_reject_ = RejectedFrame{message.channel, id};
        return not_configured();
    }
    const auto id = message.payload.size() >= 2
        ? std::optional<std::uint16_t>{static_cast<std::uint16_t>(
            (static_cast<std::uint16_t>(message.payload[0]) << 8U) |
            static_cast<std::uint16_t>(message.payload[1]))} : std::nullopt;
    const protocol::ServiceKey service{message.channel};
    // Like pinned SensorSourceService::messageHandler, service channels carry
    // their own open requests before ordinary service-message dispatch.
    if (id == static_cast<std::uint16_t>(protocol::ControlMessageId::channel_open_request)) {
        auto request = protocol::decode_channel_open_request(message.payload);
        if (!request) {
            request = protocol::decode_in_band_channel_open_request(message.payload);
        }
        protocol::ChannelOpenResponse response{protocol::ChannelOpenStatus::unsupported};
        if (!request || request.value().service == service) {
            const auto opened = negotiator_->open({request ? request.value().priority : 0, service});
            if (opened) { response = opened.value(); }
        }
        auto payload = protocol::encode(response);
        if (!payload) { return payload.error(); }
        if (auto sent = send_service_payload(message.channel, std::move(payload).value(),
                                              transport::MessageKind::control); !sent) {
            return sent.error();
        }
        if (response.status == protocol::ChannelOpenStatus::success) { ++channel_opens_; }
        return {};
    }
    if (id == static_cast<std::uint16_t>(protocol::ControlMessageId::channel_close_notification)) {
        negotiator_->close(service);
        for (const auto &descriptor : descriptors_) {
            if (descriptor.id != service) { continue; }
            if (const auto av = av_sinks_.find(descriptor.role); av != av_sinks_.end()) {
                av->second->reset();
            } else if (const auto sink = sinks_.find(descriptor.role); sink != sinks_.end()) {
                sink->second->on_channel_close();
            }
        }
        ++channel_closes_;
        return {};
    }
    if (!negotiator_->is_open(service)) {
        const auto opened = negotiator_->open({0, service});
        if (opened && opened.value().status == protocol::ChannelOpenStatus::success) {
            ++channel_opens_;
        }
    }
    ++sequence_;
    const auto at = deps_.clock.now();
    auto dispatched = negotiator_->dispatch(
        protocol::WireMessageView{message.channel, sequence_, at, message.payload, session_id_});
    if (!dispatched && dispatched.error().code() == ErrorCode::channel_not_registered) {
        last_reject_ = RejectedFrame{message.channel, id};
    }
    if (!dispatched && dispatched.error().code() == ErrorCode::ipc_queue_full) {
        for (const auto &descriptor : descriptors_) {
            if (descriptor.id != service) { continue; }
            const auto sink = av_sinks_.find(descriptor.role);
            if (sink != av_sinks_.end()) {
                last_queue_rejection_ = sink->second->last_queue_rejection();
            }
            break;
        }
    }
    return dispatched;
}

core::Result<void> WiredSession::handle_control(std::span<const std::byte> payload) {
    if (payload.size() < 2) {
        return bad_argument();
    }
    const auto high = static_cast<std::uint16_t>(static_cast<std::uint8_t>(payload[0]));
    const auto low = static_cast<std::uint16_t>(static_cast<std::uint8_t>(payload[1]));
    const auto id = static_cast<protocol::ControlMessageId>((high << 8U) | low);
    switch (id) {
    case protocol::ControlMessageId::version_response: {
        if (auth_phase_ != AuthPhase::awaiting_version) {
            return Error{ErrorCode::transport_unauthorized_peer};
        }
        auto response = protocol::decode_version_response(payload);
        if (!response) {
            return response.error();
        }
        if (response.value().status != 0) {
            (void)fail(Error{ErrorCode::protocol_version_mismatch});
            return Error{ErrorCode::protocol_version_mismatch};
        }
        ++version_responses_;
        auth_phase_ = AuthPhase::ssl_handshake;
        return drive_ssl_handshake();
    }
    case protocol::ControlMessageId::encapsulated_ssl: {
        // P2 phase guard: handshake chunks belong to the ssl_handshake phase
        // only. Before version_response this path used to reach drive_ssl_handshake
        // and could authenticate, bypassing version negotiation entirely.
        // After authentication a re-driven chunk must never re-send auth_complete
        // and never touches the handshake. Only an ENCRYPTED chunk reaches here
        // and is accepted and ignored; a plaintext one never gets this far: the
        // reassembler's latched post-handshake guard ends the session with
        // transport_plaintext_after_tls (108) first.
        if (auth_phase_ == AuthPhase::awaiting_version) {
            return Error{ErrorCode::transport_unauthorized_peer};
        }
        if (auth_phase_ == AuthPhase::authenticated) {
            return {};
        }
        auto chunk = protocol::decode_encapsulated_ssl(payload);
        if (!chunk) {
            return chunk.error();
        }
        if (!cipher_) {
            return not_configured();
        }
        ++encapsulated_ssls_;
        cipher_->give_handshake(chunk.value().bytes);
        return drive_ssl_handshake();
    }
    case protocol::ControlMessageId::auth_complete: {
        // AUTH_COMPLETE is HU->Phone, never an inbound authentication signal.
        return Error{ErrorCode::transport_unauthorized_peer};
    }
    case protocol::ControlMessageId::service_discovery_request: {
        if (!authenticated()) {
            return Error{ErrorCode::transport_unauthorized_peer};
        }
        if (!negotiator_.has_value()) {
            return not_configured();
        }
        if (auto sent = announce_services(); !sent) {
            return sent.error();
        }
        return {};
    }
    case protocol::ControlMessageId::channel_open_request: {
        if (!authenticated()) {
            return Error{ErrorCode::transport_unauthorized_peer};
        }
        if (!negotiator_.has_value()) {
            return not_configured();
        }
        auto request = protocol::decode_channel_open_request(payload);
        if (!request) {
            return request.error();
        }
        auto opened = negotiator_->open(request.value());
        if (!opened) {
            return opened.error();
        }
        if (auto sent = send_payload(opened.value()); !sent) {
            return sent.error();
        }
        ++channel_opens_;
        return {};
    }
    case protocol::ControlMessageId::audio_focus_request: {
        if (!authenticated()) {
            return Error{ErrorCode::transport_unauthorized_peer};
        }
        const auto request = protocol::decode_audio_focus_request(payload);
        if (!request) { return request.error(); }
        if (config_.on_audio_focus) {
            // The owner will answer on this thread after checking the grant.
            // A failed relay must never fall through to a local gain.
            return config_.on_audio_focus(request.value().type);
        }
        const auto state = request.value().type == protocol::AudioFocusRequestType::release
            ? protocol::AudioFocusState::loss : protocol::AudioFocusState::gain;
        return send_audio_focus({state, false});
    }
    case protocol::ControlMessageId::nav_focus_request: {
        if (!authenticated()) {
            return Error{ErrorCode::transport_unauthorized_peer};
        }
        const auto request = protocol::decode_nav_focus_request(payload);
        if (!request) { return request.error(); }
        // A release is always acknowledged as native. It does not change
        // the consumer's policy for the next request.
        const bool projected = request.value().type != protocol::NavFocusType::native;
        navigation_request_ = projected;
        return notify_navigation_focus(projected ? NavigationUpdate::policy : NavigationUpdate::release);
    }
    case protocol::ControlMessageId::byebye_request: {
        if (!authenticated()) {
            return Error{ErrorCode::transport_unauthorized_peer};
        }
        const auto request = protocol::decode_byebye_request(payload);
        if (!request) { return request.error(); }
        const auto reason = request.value().reason;
        if (config_.on_video_ui_config && (reason == protocol::ByeByeReason::not_supported
                                           || reason == protocol::ByeByeReason::not_currently_supported)) {
            config_.on_video_ui_config(channels::AvSink::UiConfigEvent::peer_session_unsupported, {});
        }
        auto encoded = protocol::encode(protocol::ByeByeResponse{});
        if (!encoded) { return encoded.error(); }
        if (auto sent = send_frames(std::move(encoded).value(), true); !sent) {
            (void)fail(sent.error());
            return sent.error();
        }
        request_stop();
        tick();
        return {};
    }
    case protocol::ControlMessageId::ping_request: {
        auto request = protocol::decode_ping_request(payload);
        if (!request) {
            return request.error();
        }
        protocol::PingResponse reply{request.value().timestamp, request.value().data};
        auto encoded = protocol::encode(reply);
        if (!encoded) {
            return encoded.error();
        }
        if (auto sent = send_frames(std::move(encoded).value(), false); !sent) {
            return sent.error();
        }
        ++pings_answered_;
        return {};
    }
    case protocol::ControlMessageId::ping_response:
        if (ping_due_) {
            note_ping_answer();
            return {};
        }
        [[fallthrough]];
    default:
        // Pinned ControlServiceChannel.cpp:231-234 continues receiving unknown IDs.
        ++unhandled_controls_;
        if (unhandled_controls_ <= 8) {
            diagnostics::Event event{};
            event.session = session_id_;
            event.kind = diagnostics::EventKind::transport_stats;
            event.monotonic_time = deps_.clock.now();
            event.fields.push_back(diagnostics::EventField::count("msg_id", (high << 8U) | low));
            event.fields.push_back(diagnostics::EventField::count(
                "auth_phase", static_cast<std::int64_t>(auth_phase_)));
            event.fields.push_back(diagnostics::EventField::count(
                "payload_bytes", static_cast<std::int64_t>(payload.size())));
            deps_.diagnostics.emit(event);
            ++diagnostics_emitted_;
        }
        return {};
    }
}

core::Result<void> WiredSession::drive_ssl_handshake() {
    if (auth_phase_ == AuthPhase::authenticated) {
        return {};
    }
    if (!cipher_) {
        return Error{ErrorCode::channel_not_registered};
    }
    auto stepped = cipher_->step_handshake();
    if (!stepped) {
        (void)fail(Error{ErrorCode::transport_unauthorized_peer});
        return stepped.error();
    }
    auto out = cipher_->take_handshake();
    if (!out.empty()) {
        if (auto sent = send_encapsulated_ssl(std::move(out)); !sent) {
            return sent.error();
        }
    }
    if (cipher_->is_active()) {
        ssl_active_ = true;
        // Latch now (not lazily on the next inbound frame): from here on the
        // phone may only send encrypted frames, even if the cipher later
        // deactivates (seal failure, mid-session revoke).
        reassembler_.require_encryption();
        // AuthResponse.status is int32; pinned MessageStatus::STATUS_SUCCESS = 0.
        auto payload = protocol::encode(protocol::AuthComplete{0});
        if (!payload) {
            return payload.error();
        }
        if (auto sent = send_frames(std::move(payload).value(), false); !sent) {
            return sent.error();
        }
        ++auth_completes_;
        auth_phase_ = AuthPhase::authenticated;
    }
    return {};
}

core::Result<std::size_t> WiredSession::send_encapsulated_ssl(std::vector<std::byte> bytes) {
    auto payload = protocol::encode(protocol::EncapsulatedSsl{std::move(bytes)});
    if (!payload) {
        return payload.error();
    }
    return send_frames(std::move(payload).value(), false);
}

core::Result<std::size_t>
WiredSession::send_payload(const protocol::ServiceDiscoveryResponse &response) {
    auto payload = protocol::encode(response);
    if (!payload) {
        return payload.error();
    }
    return send_frames(std::move(payload).value(), true);
}

core::Result<std::size_t>
WiredSession::send_payload(const protocol::ChannelOpenResponse &response) {
    auto payload = protocol::encode(response);
    if (!payload) {
        return payload.error();
    }
    return send_frames(std::move(payload).value(), true);
}

core::Result<std::size_t> WiredSession::send_frames(std::vector<std::byte> payload,
                                                    bool encrypted) {
    if (transport_ == nullptr) {
        return Error{ErrorCode::transport_unavailable};
    }
    // AASDK parity (finding P1-A): every control-channel message goes out as
    // MessageType::SPECIFIC (pinned ControlServiceChannel.cpp sends SPECIFIC at
    // all ten send sites; MessageType.hpp: SPECIFIC = 0, CONTROL = 1 << 2), so
    // the frame kind bit stays clear (conformance D19: 0x03 draws responses
    // from the S24 phone framer while 0x07 is ignored).
    transport::Message message{std::uint8_t{0}, transport::MessageKind::specific,
                               std::move(payload)};
    transport::Encryption encryption = transport::Encryption::plain;
    transport::PayloadCipher *cipher = nullptr;
    if (encrypted) {
        if (!cipher_ || !cipher_->is_active()) {
            return Error{ErrorCode::transport_unauthorized_peer};
        }
        encryption = transport::Encryption::encrypted;
        cipher = cipher_.get();
    }
    const OutboundScope outbound(*this);
    auto frames = transport::encode_message(message, encryption, cipher);
    if (!frames) {
        return frames.error();
    }
    std::size_t sent = 0;
    for (const auto &frame : frames.value()) {
        if (auto outcome = send_frame(frame); !outcome) {
            return outcome.error();
        }
        ++sent;
    }
    return sent;
}

// ---------------------------------------------------------------------------
// Input (task 26).
// ---------------------------------------------------------------------------

core::Result<void> WiredSession::send_service_payload(std::uint8_t channel,
                                                       std::vector<std::byte> payload,
                                                       transport::MessageKind kind) {
    if (!authenticated()) { return Error{ErrorCode::transport_unauthorized_peer}; }
    // Service open replies use CONTROL; ordinary service payloads stay SPECIFIC.
    // D19's SPECIFIC evidence applies to control channel 0, not service opens.
    transport::Message message{channel, kind, std::move(payload)};
    const OutboundScope outbound(*this);
    auto frames = transport::encode_message(message, transport::Encryption::encrypted, cipher_.get());
    if (!frames) { return frames.error(); }
    for (const auto& frame : frames.value()) {
        if (auto sent = send_frame(frame); !sent) { return sent.error(); }
    }
    return {};
}

core::Result<void> WiredSession::send_channel_payload(protocol::ChannelRole role,
                                                       std::vector<std::byte> payload) {
    if (!authenticated()) { return Error{ErrorCode::transport_unauthorized_peer}; }
    for (const auto& service : descriptors_) {
        if (service.role != role) { continue; }
        // Only on a channel the phone has opened on this link: discovery and
        // ChannelOpenRequest come after auth, and reset_link() closes them all.
        if (!negotiator_ || !negotiator_->is_open(service.id)) {
            return Error{ErrorCode::channel_not_registered};
        }
        return send_service_payload(static_cast<std::uint8_t>(service.id.value), std::move(payload));
    }
    return Error{ErrorCode::channel_not_registered};
}

core::Result<void> WiredSession::submit_input(const ipc::InputEvent &event) {
    const auto video = av_sinks_.find(protocol::ChannelRole::video);
    const auto command = config_.on_video_ui_config ? ipc::test_video_ui_command(event) : std::nullopt;
    if (command) {
        if (video == av_sinks_.end() || outbound_in_progress()) {
            return Error{ErrorCode::session_illegal_transition};
        }
        auto& sink = *video->second;
        const auto profile = sink.selected_profile();
        if (!profile) { return Error{ErrorCode::session_illegal_transition}; }
        const auto viewport = config_.input.touch_viewport();
        if (profile->width != viewport.width || profile->height != viewport.height) {
            return Error{ErrorCode::channel_unsupported_capability};
        }
        switch (*command) {
        case ipc::TestVideoUiCommand::full: return sink.request_ui_config(1);
        case ipc::TestVideoUiCommand::half: return sink.request_ui_config(2);
        case ipc::TestVideoUiCommand::third: return sink.request_ui_config(3);
        // Retired (#343): ui_theme in 0x8009 stalls video. Day/night is
        // SetDayNight, sent through the night-mode sensor.
        case ipc::TestVideoUiCommand::day:
        case ipc::TestVideoUiCommand::night: return Error{ErrorCode::channel_unsupported_capability};
        }
    }
    const auto *touch = std::get_if<ipc::TouchEvent>(&event);
    const auto *key = std::get_if<ipc::KeyEvent>(&event);
    const auto sent_key = key != nullptr
        ? std::find(sent_keys_.begin(), sent_keys_.end(), key->keycode) : sent_keys_.end();
    // A release may follow a press this phone already got, whatever the focus.
    const bool ends_sent_press =
        (touch != nullptr && touch->action == ipc::TouchAction::up && sent_touch_) ||
        (key != nullptr && !key->pressed && sent_key != sent_keys_.end());
    if (video != av_sinks_.end() && !video->second->input_focus_allowed() && !ends_sent_press) {
        return Error{ErrorCode::channel_unsupported_capability};
    }
    if (!input_service_.has_value()) {
        return Error{ErrorCode::channel_unsupported_capability};
    }
    auto outcome = input_service_->submit(event);
    if (outcome) {
        if (touch != nullptr && touch->action != ipc::TouchAction::move) {
            sent_touch_ = touch->action == ipc::TouchAction::down;
        } else if (key != nullptr && key->pressed && sent_key == sent_keys_.end()) {
            sent_keys_.push_back(key->keycode);
        } else if (key != nullptr && !key->pressed && sent_key != sent_keys_.end()) {
            sent_keys_.erase(sent_key);
        }
    }
    return outcome;
}

std::optional<std::uint8_t> WiredSession::input_channel() const noexcept {
    for (const auto &service : descriptors_) {
        if (service.role != protocol::ChannelRole::input) {
            continue;
        }
        const auto value = service.id.value;
        if (value > 0 && value <= 0xFF) {
            return static_cast<std::uint8_t>(value);
        }
    }
    return std::nullopt;
}

core::Result<void> WiredSession::forward_input(const input::NormalizedInput &event) {
    const auto channel = input_channel();
    if (!channel.has_value() || transport_ == nullptr || !authenticated()) {
        ++input_send_failures_;
        return Error{ErrorCode::transport_unauthorized_peer};
    }
    auto outgoing = event;
    if (auto *touch = std::get_if<input::NormalizedTouch>(&outgoing)) {
        // The phone reads touch in the pixels of the picture it is sending
        // (#486). The sink keeps its last profile after the phone stops the
        // stream, so only a running stream's size counts. Without one there is
        // no space to map into, and the touch is refused, not sent unscaled.
        const auto video = av_sinks_.find(protocol::ChannelRole::video);
        const auto stream = video != av_sinks_.end() && video->second->media_started()
            ? video->second->selected_profile() : std::nullopt;
        if (!stream) {
            ++input_send_failures_;
            return Error{ErrorCode::session_illegal_transition};
        }
        *touch = input::scale_touch(*touch, config_.input.touch_viewport(),
                                    {stream->width, stream->height});
    }
    // Finding F2: the phone-facing payload is the AAP InputReport protobuf
    // (message id 0x8001 + body), converted at this boundary - not the local
    // 24-byte IPC record. The normalized event is capability-gated upstream.
    auto payload =
        protocol::encode_input_report(outgoing, static_cast<std::uint64_t>(deps_.clock.now().count));
    if (!payload) {
        ++input_send_failures_;
        return payload.error();
    }
    transport::Message message{*channel, transport::MessageKind::specific,
                               std::move(payload).value()};
    const OutboundScope outbound(*this);
    auto frames =
        transport::encode_message(message, transport::Encryption::encrypted, cipher_.get());
    if (!frames) {
        ++input_send_failures_;
        return frames.error();
    }
    for (const auto &frame : frames.value()) {
        if (auto outcome = send_frame(frame); !outcome) {
            ++input_send_failures_;
            return outcome.error();
        }
    }
    ++input_sends_;
    return {};
}

// ---------------------------------------------------------------------------
// Diagnostics (task 19): redacted lifecycle telemetry.
// ---------------------------------------------------------------------------

void WiredSession::emit(std::string_view identity_key) {
    diagnostics::Event event{};
    event.session = session_id_;
    event.kind = diagnostics::EventKind::session_state_changed;
    event.monotonic_time = deps_.clock.now();
    event.fields.push_back(diagnostics::EventField::text(
        "to_state", std::string{session::to_string(lifecycle_.state())}));
    event.fields.push_back(diagnostics::EventField::text(
        "transport", config_.lifecycle.link == session::LinkKind::wireless ? "wireless" : "usb"));
    if (lifecycle_.state() == session::State::failed) {
        if (const auto failure = lifecycle_.failure()) {
            event.fields.push_back(diagnostics::EventField::count(
                "error_code", static_cast<std::int64_t>(failure->code())));
        }
    }
    if (!identity_key.empty()) {
        // Pseudonymized by the task-19 boundary: the raw key never leaves.
        event.fields.push_back(
            diagnostics::EventField::identifier("phone_id", std::string{identity_key}));
    }
    deps_.diagnostics.emit(event);
    ++diagnostics_emitted_;
}

void WiredSession::note_state(std::string_view identity_key) {
    if (lifecycle_.state() == last_state_) {
        return;
    }
    last_state_ = lifecycle_.state();
    switch (last_state_) {
    case session::State::reconnecting:
    case session::State::failed:
    case session::State::stopping:
    case session::State::disconnected:
        if (config_.content_margins) config_.content_margins->end();
        reset_navigation_link();
        reset_owned_av();
        break;
    default: break;
    }
    emit(identity_key);
    // A state change is the only place a recovery attempt can RESOLVE outside
    // its opening event: acceptance is gated on State::active (item 1), and any
    // terminal exit ends the attempt as failed so it can never be accepted
    // later (deadline/negotiation failure, or a cancelled teardown).
    switch (last_state_) {
    case session::State::active:
        resolve_recovery(RecoveryStatus::accepted, std::nullopt);
        break;
    case session::State::failed: {
        std::optional<std::int64_t> code;
        if (lifecycle_.failure().has_value()) {
            code = static_cast<std::int64_t>(lifecycle_.failure()->code());
        }
        resolve_recovery(RecoveryStatus::failed, code);
        break;
    }
    case session::State::stopping:
    case session::State::disconnected:
        resolve_recovery(RecoveryStatus::failed,
                         static_cast<std::int64_t>(ErrorCode::cancelled));
        break;
    default:
        break;
    }
}

void WiredSession::note_recovery(session::Event event, const core::Result<void> &outcome) {
    switch (event) {
    case session::Event::link_lost:
        if (outcome.has_value()) {
            recovery_in_flight_ = true;
            recovery_reason_ = "link lost";
            emit_recovery("link lost", RecoveryStatus::pending, std::nullopt);
        }
        break;
    case session::Event::reconnect:
    case session::Event::recover: {
        ++reconnect_attempts_;
        const char *reason = event == session::Event::recover ? "peer disconnected" : "link lost";
        recovery_reason_ = reason;
        recovery_in_flight_ = true;
        if (!outcome.has_value()) {
            resolve_recovery(RecoveryStatus::failed,
                             std::optional<std::int64_t>{
                                 static_cast<std::int64_t>(outcome.error().code())});
            break;
        }
        // Gate acceptance on active (item 1): a successful reconnect only
        // CONNECTS, so the attempt stays pending until the state reaches
        // active; only recover can land straight in active.
        if (lifecycle_.state() == session::State::active) {
            resolve_recovery(RecoveryStatus::accepted, std::nullopt);
        } else {
            emit_recovery(reason, RecoveryStatus::pending, std::nullopt);
        }
        break;
    }
    default:
        break;
    }
}

void WiredSession::resolve_recovery(RecoveryStatus status, std::optional<std::int64_t> code) {
    if (!recovery_in_flight_) {
        return;
    }
    recovery_in_flight_ = false;
    if (status == RecoveryStatus::failed) {
        ++recovery_failures_;
    }
    emit_recovery(recovery_reason_, status, code);
}

void WiredSession::emit_recovery(const char *reason, RecoveryStatus status,
                                 std::optional<std::int64_t> code) {
    const std::string_view status_text = status == RecoveryStatus::accepted ? "accepted"
                                         : status == RecoveryStatus::failed ? "failed"
                                                                            : "pending";
    diagnostics::Event event{};
    event.session = session_id_;
    event.kind = diagnostics::EventKind::reconnect;
    event.monotonic_time = deps_.clock.now();
    event.fields.push_back(diagnostics::EventField::text("reason", std::string{reason}));
    event.fields.push_back(diagnostics::EventField::text("status", std::string{status_text}));
    event.fields.push_back(
        diagnostics::EventField::count("retries", static_cast<std::int64_t>(reconnect_attempts_)));
    event.fields.push_back(
        diagnostics::EventField::count("errors", static_cast<std::int64_t>(recovery_failures_)));
    if (code.has_value()) {
        event.fields.push_back(diagnostics::EventField::count("code", *code));
    }
    event.fields.push_back(diagnostics::EventField::text(
        "transport", config_.lifecycle.link == session::LinkKind::wireless ? "wireless" : "usb"));
    // Identity attribution (item 3, same attribution as the link-error event):
    // the recovery record names the admitted phone so a harness can correlate a
    // state/flow transition to the intended device. Pseudonymized by the
    // boundary like every identity that leaves.
    if (!last_identity_key_.empty()) {
        event.fields.push_back(
            diagnostics::EventField::identifier("phone_id", last_identity_key_));
    }
    deps_.diagnostics.emit(event);
    ++diagnostics_emitted_;
}

bool WiredSession::video_projecting() const noexcept {
    // Wireless A/V can start while bootstrap confirmation still gates active.
    const auto state = lifecycle_.state();
    const bool wireless_negotiating = config_.lifecycle.link == session::LinkKind::wireless
        && state == session::State::negotiating;
    if ((state != session::State::active && !wireless_negotiating) || !authenticated()) {
        return false;
    }
    const auto video = av_sinks_.find(protocol::ChannelRole::video);
    return video != av_sinks_.end() && video->second->video_projecting();
}

std::optional<protocol::VideoProfile> WiredSession::selected_video_profile() const noexcept {
    const auto video = av_sinks_.find(protocol::ChannelRole::video);
    if (video == av_sinks_.end()) {
        return std::nullopt;
    }
    return video->second->selected_profile();
}

void WiredSession::reset_navigation_link() noexcept {
    navigation_request_.reset();
    navigation_policy_sent_ = true; // Standalone needs no unsolicited grant.
}

core::Result<void> WiredSession::notify_navigation_focus(NavigationUpdate update) {
    const bool phone = update == NavigationUpdate::policy && phone_navigation_focus_;
    const auto type = phone ? protocol::NavFocusType::projected : protocol::NavFocusType::native;
    auto encoded = protocol::encode(protocol::NavFocusNotification{type});
    if (!encoded) return encoded.error();
    if (auto sent = send_frames(std::move(encoded).value(), true); !sent) return sent.error();
    // Cache exactly what reached this link. A release only acknowledges
    // the phone's intent and says nothing about the next grant.
    if (update == NavigationUpdate::policy) navigation_policy_sent_ = phone;
    return {};
}

core::Result<void> WiredSession::send_audio_focus(protocol::AudioFocusNotification notification) {
    if (!authenticated()) return Error{ErrorCode::transport_unauthorized_peer};
    auto encoded = protocol::encode(notification);
    if (!encoded) return encoded.error();
    if (auto sent = send_frames(std::move(encoded).value(), true); !sent) return sent.error();
    return {};
}

core::Result<void> WiredSession::sync_navigation_focus(bool phone) {
    phone_navigation_focus_ = phone;
    // A transport may checkpoint again as the interrupted read unwinds.
    if (receive_error_) return *receive_error_;
    if (navigation_policy_sent_ == phone || !authenticated() || outbound_in_progress() ||
        (state() != session::State::negotiating && state() != session::State::active &&
         state() != session::State::degraded)) return {};
    return notify_navigation_focus(NavigationUpdate::policy);
}

core::Result<void> WiredSession::set_screen_visible(bool visible) {
    const auto video = av_sinks_.find(protocol::ChannelRole::video);
    if (video == av_sinks_.end() || (visible && outbound_in_progress())) {
        return Error{ErrorCode::session_illegal_transition};
    }
    pending_video_idr_.reset();
    // Close locally even from an I/O checkpoint. ScreenGate retries the
    // native notification at the next safe session turn.
    return video->second->set_screen_visible(visible, !outbound_in_progress());
}

core::Result<void> WiredSession::request_video_idr(bool focus_transition) {
    if (!video_projecting()) {
        return Error{ErrorCode::session_illegal_transition};
    }
    if (outbound_in_progress()) {
        pending_video_idr_ = pending_video_idr_.value_or(false) || focus_transition;
        return {};
    }
    const auto video = av_sinks_.find(protocol::ChannelRole::video);
    const auto result = video->second->request_video_idr(focus_transition);
    if (!result && result.error().code() == ErrorCode::channel_focus_restore_failed) {
        // Phone may be stranded in native focus; tear the session down rather than
        // continuing with dead projection.
        (void)fail(result.error());
    }
    return result;
}

core::Result<void> WiredSession::service_pending_video_idr() {
    if (outbound_in_progress() || !pending_video_idr_) { return {}; }
    const bool transition = *pending_video_idr_;
    pending_video_idr_.reset();
    if (!video_projecting()) { return {}; }
    return request_video_idr(transition);
}

core::Result<void> WiredSession::open_io(core::Deadline::Clock::time_point deadline,
                                         const core::CancellationToken &token) {
    active_io_deadline_ = deadline;
    active_io_token_ = token;
    transport_->set_io_deadline(deadline);
    return transport_->open(token);
}

} // namespace aa::app
