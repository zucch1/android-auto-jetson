// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Wired end-to-end projection integrator (task 30). This is the WIRING layer
// that composes the already-qualified modules into one wired projection path;
// it reimplements none of them:
//
//   transport::Transport (task 28 USB/AOA, or a fake)  ->  session::Lifecycle
//   (task 17: admission, deadlines, cancel, reconnect)  ->  the shared frame
//   codec (task 16 FrameStreamParser/MessageReassembler)  ->  channels::
//   Negotiator/ServiceRegistry (task 18: discovery/open/dispatch)  ->  the
//   registered per-role protocol::MessageSink consumers (the task-22 video
//   producer path, the task-25 audio router, ...). Input (task 26) runs the
//   receiver-side input::InputService over an ipc::InputEvent and forwards the
//   normalized event onto the input service channel over the same transport.
//   diagnostics::Diagnostics (task 19) records redacted lifecycle/transport
//   telemetry along the path.
//
// TRUST (task 27): admission is delegated to session::Lifecycle, which consults
// the trust::TrustStore on every connect/reconnect/recover. This class never
// approves a phone: an approved phone reaches active, an unknown/rejected one
// fails closed, and a mid-session revoke (store no longer approves) makes the
// next reconnect attempt fail closed instead of resuming.
//
// Threading: caller-driven; one thread at a time (the session thread). No
// internal threads are created. The attached transport is owned elsewhere and
// must outlive the session while attached.
//
// AAP wire encoding note: control/service frames use the project's own message
// codec (protocol::encode + transport::encode_message). The phone-bound input
// payload is the real AAP InputReport protobuf (protocol::encode_input_report),
// converted at the input boundary - not the local IPC record.

#include <aa/channels/AvSink.hpp>
#include <aa/channels/Negotiator.hpp>
#include <aa/channels/Services.hpp>
#include <aa/config/ContentMargins.hpp>
#include <aa/core/Cancellation.hpp>
#include <aa/core/Error.hpp>
#include <aa/core/Ids.hpp>
#include <aa/core/Result.hpp>
#include <aa/diagnostics/Diagnostics.hpp>
#include <aa/input/Capability.hpp>
#include <aa/input/InputService.hpp>
#include <aa/ipc/InputSocket.hpp>
#include <aa/protocol/Messages.hpp>
#include <aa/protocol/Protocol.hpp>
#include <aa/session/Clock.hpp>
#include <aa/session/Events.hpp>
#include <aa/session/Lifecycle.hpp>
#include <aa/session/Session.hpp>
#include <aa/transport/Frames.hpp>
#include <aa/transport/Framing.hpp>
#include <aa/transport/Transport.hpp>
#include <aa/trust/Trust.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace aa::app {

// Non-owning collaborators supplied by the receiver entry point (or a test).
struct WiredSessionDeps final {
    trust::TrustStore &trust;              // task 27 admission source
    session::MonotonicClock &clock;        // session-phase clock
    diagnostics::Diagnostics &diagnostics; // task 19 redacted telemetry
};

struct WiredSessionConfig final {
    // Caller phase budgets plus the wired reconnect budget selection.
    session::LifecycleConfig lifecycle{{{}, {}, core::Milliseconds{15'000}, {}}};
    // task 26 capability-gated input (bench defaults: keyboard/D-pad +
    // mouse-to-touch, no vehicle sensors).
    bool input_enabled{true};
    input::CapabilityDescriptor input = input::CapabilityDescriptor::bench_defaults();
    core::SessionId session{core::SessionId{1}};
    // Owner-thread callback once a new video stream can accept a focus nudge.
    std::function<core::Result<void>()> on_video_start{};
    channels::AvSink::UiConfigObserver on_video_ui_config{};
    config::ContentMargins* content_margins{};
    // Owner-thread callback with the screen description content_margins gave
    // this session's service discovery, in its primary stream's pixels (#221).
    std::function<void(const config::Screen&)> on_screen_advertised{};
    channels::AvSink::AckObserver on_av_ack{};
    // Owner-thread policy seam. Empty preserves the local standalone policy.
    std::function<core::Result<void>(protocol::AudioFocusRequestType)> on_audio_focus{};
};

class WiredSession final {
  public:
    struct RejectedFrame final {
        std::uint8_t channel{};
        std::optional<std::uint16_t> msg_id{};
        [[nodiscard]] friend bool operator==(const RejectedFrame&,
                                             const RejectedFrame&) = default;
    };

    WiredSession(WiredSessionDeps deps, WiredSessionConfig config = WiredSessionConfig{});
    ~WiredSession();

    WiredSession(const WiredSession &) = delete;
    WiredSession &operator=(const WiredSession &) = delete;
    WiredSession(WiredSession &&) = delete;
    WiredSession &operator=(WiredSession &&) = delete;

    // ---- Session / trust (thin delegation to session::Lifecycle) ----
    // Every call re-decides admission from the TrustStore; nothing is approved
    // here. phone_discovered is the wired identity event; a revoke that removes
    // the identity makes the following reconnect/recover fail closed.
    [[nodiscard]] core::Result<void> apply(session::Event event);
    [[nodiscard]] core::Result<void> phone_discovered(const trust::PhoneIdentity &identity);
    [[nodiscard]] core::Result<void> fail(Error reason);
    void tick();
    void request_stop() noexcept;
    [[nodiscard]] bool send_goodbye();
    [[nodiscard]] bool sending_goodbye() const noexcept { return sending_goodbye_; }

    // Per-link lifecycle: attach_transport() begins a FRESH link and drops
    // every per-link artifact of the previous one - wire parser, reassembler
    // and its cipher binding, negotiated channel state, the auth phase and the
    // previous link's cipher. Call order per link is attach_transport() first,
    // then attach_cipher(); sealing is impossible until the new link's cipher
    // handshake completes.
    void attach_transport(transport::Transport *transport) noexcept;

    // AAP authentication/TLS handshake (finding F1). Attach the negotiated TLS
    // cipher seam (the HU-side handshake cipher) AFTER attach_transport(); the
    // same cipher object is bound into the message reassembler so inbound E=1
    // records open with it once the handshake completes (P1-C). Attach a FRESH
    // cipher per link (initial attach and every reconnect), bound to the
    // currently admitted identity - never reuse a prior link's cipher.
    // The phone-side control progression is: version_response -> exchange
    // encapsulated_ssl handshake chunks -> auth_complete. Media/input channel
    // traffic is refused until authenticated(); post-auth outbound frames use
    // the negotiated cipher (not plaintext).
    void attach_cipher(std::unique_ptr<transport::HandshakingCipher> cipher) noexcept;
    [[nodiscard]] bool authenticated() const noexcept {
        return auth_phase_ == AuthPhase::authenticated;
    }

    [[nodiscard]] session::State state() const noexcept { return lifecycle_.state(); }
    [[nodiscard]] std::optional<Error> failure() const noexcept { return lifecycle_.failure(); }
    [[nodiscard]] core::CancellationToken token() const noexcept { return lifecycle_.token(); }
    [[nodiscard]] core::Deadline io_deadline(bool writing = false) const noexcept;

    // ---- Channel services (task 18) ----
    // Validate the negotiated service descriptors and build the negotiator.
    // Call once before announce_services/register_sink-over-registry.
    [[nodiscard]] core::Result<void> configure(std::vector<protocol::ServiceDescriptor> services);

    // Register the consumer for one channel role (e.g. the video producer
    // forwarder, the audio router forwarder). Non-owning; must outlive the
    // session. Registering a role twice is refused.
    [[nodiscard]] core::Result<void> register_sink(protocol::ChannelRole role,
                                                    protocol::MessageSink &sink);

    // Own the negotiated AV boundary; raw_sink remains non-owning and receives
    // only stripped media. Requires a configured AV descriptor for this role.
    [[nodiscard]] core::Result<void> register_av_sink(protocol::ChannelRole role,
                                                     protocol::MessageSink &raw_sink,
                                                     std::uint32_t max_unacked = 1);

    // Opt-in borrowed-view submission; delivery must copy before returning.
    // Complete later on the session thread, never directly from a worker.
    [[nodiscard]] core::Result<void> register_deferred_av_sink(protocol::ChannelRole role,
                                                              channels::DeferredAvDelivery delivery);
    // Stale/duplicate completions do nothing. Worker failures must also be
    // latched independently by the owner, even if their delivery is stale.
    [[nodiscard]] core::Result<void> complete_av_delivery(channels::AvDeliveryId id,
                                                         core::Result<void> result);

    // Publish the service-discovery response for the configured services and
    // send it over the transport. Returns the number of frames sent.
    [[nodiscard]] core::Result<std::size_t> announce_services();

    // AAP VersionRequest (HU -> phone) as the pinned AASDK wire form: control
    // channel, SPECIFIC frame kind (conformance F-A; the CONTROL-kind variant
    // is ignored by real phones). This is the first frame the phone expects
    // after the wired link is up. Returns the number of frames sent.
    [[nodiscard]] core::Result<std::size_t> send_version_request(std::uint16_t major,
                                                                 std::uint16_t minor);

    // ---- Media pump ----
    // Read exactly one frame from the attached transport, reassemble it and
    // route it (control -> negotiation reply, media -> the registered sink).
    // Returns true when a complete message was routed. A transport/reassembly
    // failure is returned typed (and the underlying channel is terminal).
    // While a USB session is active it also returns false when a ping is due.
    [[nodiscard]] core::Result<bool> poll_transport();
    // From a receive checkpoint only. Wake this read with the original
    // write error, leaving the session cancellation token usable for recovery.
    void interrupt_receive(Error error) noexcept;
    // Service budget only: idle/incomplete input yields false, not a timeout.
    [[nodiscard]] core::Result<bool> poll_transport(core::Deadline::Clock::time_point until);

    // An active USB session pings the phone this often, and once the phone has answered a ping
    // the link ends with transport_peer_silent after kPeerSilenceLimit without a single byte.
    // Recovery must finish within 5 s and the USB reset plus reconnect take about 2.5 s of that.
    // The phone gets at least the difference of the two, 1 s, to answer.
    static constexpr std::chrono::milliseconds kPingInterval{500};
    static constexpr std::chrono::milliseconds kPeerSilenceLimit{1500};

    // ---- Input (task 26) ----
    // Capability-gate one display input event and forward the normalized event
    // onto the input service channel over the transport. Touches are scaled to
    // the running video stream's size, and refused (session_illegal_transition)
    // while no stream is running. Both receivers send all input through here.
    [[nodiscard]] core::Result<void> submit_input(const ipc::InputEvent &event);

    // One encrypted SPECIFIC payload on the role's service channel. Refused
    // (transport_unauthorized_peer) before auth and (channel_not_registered)
    // while the phone has not opened that channel on this link.
    [[nodiscard]] core::Result<void>
    send_channel_payload(protocol::ChannelRole role, std::vector<std::byte> payload);

    void service_content_margins();
    // Apply now (#221): queue one live insets update for the video channel.
    // service_content_margins() sends it outside an outbound message, but
    // only when the running stream is still `request.stream` and the insets
    // still keep the screen rules and pane floor there (else it fails
    // unsent). The phone's 0x800A echo confirms it within kLiveInsetsTimeout.
    // A newer queue replaces an unsent or unconfirmed one, which then fails.
    static constexpr auto kLiveInsetsTimeout = std::chrono::milliseconds{750};
    void queue_live_insets(const config::LiveInsetsRequest& request);
    struct LiveInsetsResult final {
        std::uint32_t id{};
        bool applied{};
        friend bool operator==(const LiveInsetsResult&, const LiveInsetsResult&) = default;
    };
    // One settled request (oldest first), once each.
    [[nodiscard]] std::optional<LiveInsetsResult> take_live_insets_result(std::chrono::steady_clock::time_point now);
    // Counts links (attach_transport). Insets confirmed on an earlier link
    // are gone with it; the new link advertises its discovery insets.
    [[nodiscard]] std::uint64_t link_epoch() const noexcept { return link_epoch_; }
    // #361: the content and stable insets every later link advertises at
    // service discovery, from the live insets request `id`, given in the
    // pixels of the configured screen (the first offered stream). Kept only
    // when the configured screen with them still keeps the screen rules and
    // pane floor on every offered stream; false leaves the previous ones.
    // Not for a session with content margins (they own its screen).
    [[nodiscard]] bool set_discovery_insets(std::uint32_t id, const config::ScreenInsets& content,
                                            const config::ScreenInsets& stable);
    // Resolve the optional sensor at discovery, after the consumer has
    // had a chance to opt in. The sensor sink freezes the decision per link.
    void set_location_offer(std::function<bool()> offer) { location_offer_ = std::move(offer); }
    // Asked in each service discovery that lists a touchscreen, and only then:
    // true lists driving status beside it (#431, SensorSink::offer_driving_status).
    void set_driving_status_offer(std::function<bool()> offer) { driving_status_offer_ = std::move(offer); }
    // Called just before each service discovery response is built (sessions
    // without content margins), so the owner can hand over the latest
    // request it received: a relink then carries it (#367).
    void set_before_discovery(std::function<void()> refresh) { before_discovery_ = std::move(refresh); }
    // The content and stable insets this link's service discovery response
    // carried: the latest discovery insets accepted before it was built,
    // else the configured screen's. nullopt until it was sent. Frozen for
    // the link: a repeat discovery on it re-sends the same insets.
    struct AdvertisedInsets final {
        std::optional<config::ScreenInsets> content{}, stable{};
        friend bool operator==(const AdvertisedInsets&, const AdvertisedInsets&) = default;
    };
    [[nodiscard]] std::optional<AdvertisedInsets> link_advertised_insets() const noexcept { return link_advertised_; }
    [[nodiscard]] bool video_projecting() const noexcept;
    [[nodiscard]] std::optional<protocol::VideoProfile> selected_video_profile() const noexcept;
    [[nodiscard]] bool has_video_start_hook() const noexcept { return static_cast<bool>(config_.on_video_start); }
    [[nodiscard]] core::Result<void> send_audio_focus(protocol::AudioFocusNotification notification);
    // Session thread only. Call each turn to flush a pre-auth or deferred change.
    [[nodiscard]] core::Result<void> sync_navigation_focus(bool phone);
    [[nodiscard]] std::optional<bool> take_navigation_request() noexcept {
        const auto request = navigation_request_;
        navigation_request_.reset();
        return request;
    }

    [[nodiscard]] core::Result<void> set_screen_visible(bool visible);
    // During an outbound message, success admits a coalesced pending request;
    // a transition takes precedence over a nudge. Owner/read checkpoints drain it.
    [[nodiscard]] core::Result<void> request_video_idr(bool focus_transition = false);
    [[nodiscard]] bool outbound_in_progress() const noexcept { return outbound_depth_ != 0; }
    // Owner loop or read checkpoint only; never drain from an outbound scope destructor.
    [[nodiscard]] core::Result<void> service_pending_video_idr();

    // Observed counters (diagnostics/tests). The negotiation counters
    // (channel_opens, version_responses, pings_answered, encapsulated_ssls,
    // auth_completes, unhandled_controls) are PER-LINK: attach_transport() zeroes them with the
    // link state. input_sends/input_send_failures/diagnostics_emitted are
    // run-cumulative telemetry.
    [[nodiscard]] std::uint64_t diagnostics_emitted() const noexcept {
        return diagnostics_emitted_;
    }

    [[nodiscard]] std::uint64_t input_sends() const noexcept { return input_sends_; }
    [[nodiscard]] std::uint64_t input_send_failures() const noexcept {
        return input_send_failures_;
    }
    [[nodiscard]] std::uint64_t channel_opens() const noexcept { return channel_opens_; }
    [[nodiscard]] std::uint64_t unhandled_controls() const noexcept { return unhandled_controls_; }
    [[nodiscard]] std::uint64_t channel_closes() const noexcept { return channel_closes_; }
    [[nodiscard]] std::optional<RejectedFrame> last_reject() const noexcept { return last_reject_; }
    // Scoped to the last poll, copied before teardown; cleared by the next poll
    // or new link, not by AV invalidation/completion/lifecycle cleanup.
    [[nodiscard]] std::optional<diagnostics::QueueRejection> last_queue_rejection() const noexcept {
        return last_queue_rejection_;
    }
    [[nodiscard]] std::uint64_t version_responses() const noexcept { return version_responses_; }
    [[nodiscard]] std::uint64_t pings_answered() const noexcept { return pings_answered_; }
    // The longest wait for an answer to our own pings in the whole run, to compare with
    // kPeerSilenceLimit. nullopt: none answered.
    [[nodiscard]] std::optional<std::chrono::milliseconds> slowest_ping() const noexcept { return slowest_ping_; }
    [[nodiscard]] std::uint64_t encapsulated_ssls() const noexcept { return encapsulated_ssls_; }
    [[nodiscard]] std::uint64_t auth_completes() const noexcept { return auth_completes_; }

    // ---- Recovery telemetry (task 31 additive seam) ----
    // Counts reconnect/recover attempts and failed recovery outcomes observed on
    // the session; each is emitted as a redacted EventKind::reconnect diagnostic.
    // Purely additive observability: the lifecycle transitions and the delegated
    // TrustStore admission decisions are unchanged.
    [[nodiscard]] std::uint64_t reconnect_attempts() const noexcept { return reconnect_attempts_; }
    [[nodiscard]] std::uint64_t recovery_failures() const noexcept { return recovery_failures_; }
    void fail_next_send_for_test(Error error) noexcept { pending_send_error_for_test_ = error; }
    [[nodiscard]] bool has_pending_send_error_for_test() const noexcept {
        return pending_send_error_for_test_.has_value();
    }

  private:
    void reset_navigation_link() noexcept;
    enum class NavigationUpdate { policy, release };
    [[nodiscard]] core::Result<void> notify_navigation_focus(NavigationUpdate update);
    class InputForwarder;
    // Covers encoding and every frame of a message, including write checkpoints.
    struct OutboundScope {
        unsigned &depth;
        explicit OutboundScope(WiredSession &owner) noexcept : depth(owner.outbound_depth_) {
            ++depth;
        }
        ~OutboundScope() { --depth; }
    };
    // Declared after DeadlineCancellation: the suspended caller's timer/source
    // stays alive until this scope restores its exact installed context.
    struct IoScope {
        WiredSession &session;
        transport::Transport *original;
        std::optional<core::Deadline::Clock::time_point> deadline;
        std::optional<core::CancellationToken> token;
        explicit IoScope(WiredSession &owner) noexcept
            : session(owner), original(owner.transport_), deadline(owner.active_io_deadline_),
              token(owner.active_io_token_) {}
        ~IoScope() {
            session.active_io_deadline_ = deadline;
            session.active_io_token_ = token;
            if (session.transport_ == original && original != nullptr && deadline && token) {
                original->set_io_deadline(*deadline);
                (void)original->open(*token);
            }
        }
    };
    [[nodiscard]] core::Result<void> open_io(core::Deadline::Clock::time_point deadline,
                                             const core::CancellationToken &token);
    bool sending_goodbye_{};
    [[nodiscard]] core::Result<void> send_frame(std::span<const std::byte> frame);
    [[nodiscard]] Error io_error(Error reason, const core::Deadline &deadline);
    // Ping an active phone when due. Nothing else shows that Android Auto died on USB (#504):
    // the phone stays in accessory mode and the bus looks healthy.
    [[nodiscard]] core::Result<void> service_ping();
    void note_ping_answer() noexcept;
    [[nodiscard]] core::Result<bool>
    poll_transport_impl(std::optional<core::Deadline::Clock::time_point> until);

    // AAP authentication progression (finding F1).
    enum class AuthPhase { awaiting_version, ssl_handshake, authenticated };

    [[nodiscard]] core::Result<void> route(const transport::Message &message);
    [[nodiscard]] core::Result<void> handle_control(std::span<const std::byte> payload);
    [[nodiscard]] core::Result<void> drive_ssl_handshake();
    void reset_link() noexcept;
    void observe_ui_config(channels::AvSink&);
    void note_ui_echo(const protocol::VideoUiConfig&);
    void service_live_insets(channels::AvSink&);
    void settle_live_insets(std::uint32_t id, bool applied);
    std::optional<config::LiveInsetsRequest> live_insets_queued_{};
    std::optional<config::LiveInsetsRequest> live_insets_sent_{};
    std::chrono::steady_clock::time_point live_insets_deadline_{};
    std::vector<LiveInsetsResult> live_insets_results_{};
    std::uint64_t link_epoch_{};
    struct DiscoveryInsets final {
        std::uint32_t id{};
        config::ScreenInsets content{}, stable{};
    };
    std::optional<DiscoveryInsets> discovery_insets_{};  // the latest accepted
    std::function<bool()> location_offer_{};
    std::function<bool()> driving_status_offer_{};
    std::function<void()> before_discovery_{};
    std::optional<AdvertisedInsets> link_advertised_{};
    void reset_owned_av() noexcept;
    [[nodiscard]] core::Result<std::size_t>
    send_payload(const protocol::ServiceDiscoveryResponse &response);
    [[nodiscard]] core::Result<std::size_t>
    send_payload(const protocol::ChannelOpenResponse &response);
    [[nodiscard]] core::Result<std::size_t> send_encapsulated_ssl(std::vector<std::byte> bytes);
    [[nodiscard]] core::Result<std::size_t> send_frames(std::vector<std::byte> payload,
                                                        bool encrypted);
    [[nodiscard]] core::Result<void> forward_input(const input::NormalizedInput &event);
    [[nodiscard]] core::Result<void> send_service_payload(std::uint8_t channel,
                                                         std::vector<std::byte> payload,
                                                         transport::MessageKind kind =
                                                             transport::MessageKind::specific);
    [[nodiscard]] std::optional<std::uint8_t> input_channel() const noexcept;

    void note_state(std::string_view identity_key = {});
    void emit(std::string_view identity_key = {});
    enum class RecoveryStatus : std::uint8_t { pending, accepted, failed };
    void note_recovery(session::Event event, const core::Result<void> &outcome);
    void emit_recovery(const char *reason, RecoveryStatus status, std::optional<std::int64_t> code);
    void resolve_recovery(RecoveryStatus status, std::optional<std::int64_t> code);

    WiredSessionDeps deps_;
    WiredSessionConfig config_;
    session::Lifecycle lifecycle_;
    channels::ServiceRegistry registry_;
    std::vector<protocol::ServiceDescriptor> descriptors_;
    std::optional<channels::Negotiator> negotiator_;
    std::map<protocol::ChannelRole, protocol::MessageSink *> sinks_;
    std::uint64_t av_generation_{};
    std::map<protocol::ChannelRole, std::unique_ptr<channels::AvSink>> av_sinks_;
    transport::FrameStreamParser parser_{};
    transport::MessageReassembler reassembler_{};
    std::unique_ptr<InputForwarder> input_forwarder_{};
    std::optional<input::InputService> input_service_{};
    transport::Transport *transport_{nullptr};
    unsigned outbound_depth_{};
    std::optional<bool> pending_video_idr_{};
    std::optional<core::Deadline::Clock::time_point> active_io_deadline_{};
    std::optional<core::CancellationToken> active_io_token_{};
    std::unique_ptr<transport::HandshakingCipher> cipher_{};
    AuthPhase auth_phase_{AuthPhase::awaiting_version};
    bool ssl_active_{false};
    core::SessionId session_id_{core::SessionId{1}};
    session::State last_state_{session::State::disconnected};
    std::uint64_t sequence_{0};
    std::uint64_t diagnostics_emitted_{0};
    std::uint64_t input_sends_{0};
    std::uint64_t input_send_failures_{0};
    bool sent_touch_{false};                // finger down sent on this link, not yet up
    std::vector<std::int32_t> sent_keys_{}; // keys down sent on this link, not yet up
    std::uint64_t channel_opens_{0};
    core::DeadlineCancellation* active_receive_{};
    std::optional<Error> receive_error_;
    std::optional<core::Deadline::Clock::time_point> ping_due_{};     // set while pinging
    std::optional<core::Deadline::Clock::time_point> ping_waiting_{}; // oldest unanswered ping
    std::optional<std::chrono::milliseconds> slowest_ping_{};
    // The link ended this way, perhaps in a send whose caller dropped the error.
    bool peer_silent_{false};
    bool phone_navigation_focus_{true};
    bool navigation_policy_sent_{true};
    std::optional<bool> navigation_request_;
    std::uint64_t unhandled_controls_{0};
    std::uint64_t channel_closes_{0};
    std::optional<RejectedFrame> last_reject_{};
    std::optional<diagnostics::QueueRejection> last_queue_rejection_{};
    std::uint64_t version_responses_{0};
    std::uint64_t pings_answered_{0};
    std::uint64_t encapsulated_ssls_{0};
    std::uint64_t auth_completes_{0};
    std::uint64_t reconnect_attempts_{0};
    std::uint64_t recovery_failures_{0};
    bool recovery_in_flight_{false};
    const char *recovery_reason_{"link lost"};
    std::string last_identity_key_{};
    std::optional<Error> pending_send_error_for_test_{};
};

} // namespace aa::app
