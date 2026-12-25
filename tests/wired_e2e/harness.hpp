// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Shared test-only doubles and frame builders for the task-30 wired
// end-to-end suite. All payloads are fixed synthetic bytes; no live capture.

#include <aa/app/WiredSession.hpp>
#include <aa/diagnostics/Diagnostics.hpp>
#include <aa/ipc/VideoChannel.hpp>
#include <aa/protocol/Messages.hpp>
#include <aa/transport/Frames.hpp>
#include <aa/transport/Framing.hpp>

// Private (non-installed) router seam: the test wires the real task-25 router
// around a recording sink instead of the PipeWire default sink. Included at
// file scope (never inside the test namespace) so its nested namespaces stay
// top-level.
#ifdef AA_WIRED_HAS_AUDIO_ROUTER
#include "../../src/audio/AudioSinkFactory.hpp"
#endif

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace wiredtest {

// Scripted transport double: the fake wired link. Serves queued inbound frames
// and records every outbound frame; open()/close() are counted.
class ScriptedTransport final : public aa::transport::Transport {
  public:
    [[nodiscard]] aa::transport::Kind kind() const noexcept override {
        return aa::transport::Kind::usb_aoa;
    }

    aa::core::Result<void> open(aa::core::CancellationToken cancellation) override {
        token_ = cancellation;
        open_ = true;
        ++open_calls_;
        return {};
    }

    aa::core::Result<void> send(std::span<const std::byte> frame) override {
        if (!open_) {
            return aa::Error{aa::ErrorCode::transport_closed};
        }
        if (on_send) {
            if (auto hook = on_send(); !hook) return hook.error();
        }
        if (fail_send_at_ == sent_.size()) {
            return aa::Error{aa::ErrorCode::transport_io};
        }
        sent_.emplace_back(frame.begin(), frame.end());
        return {};
    }

    aa::core::Result<std::vector<std::byte>> receive() override {
        if (!open_) {
            return aa::Error{aa::ErrorCode::transport_closed};
        }
        if (inbound_.empty()) {
            return aa::Error{aa::ErrorCode::transport_closed};
        }
        auto frame = std::move(inbound_.front());
        inbound_.erase(inbound_.begin());
        return frame;
    }

    void close() noexcept override {
        open_ = false;
        ++close_calls_;
    }

    void push_inbound(std::vector<std::byte> frame) { inbound_.push_back(std::move(frame)); }
    void clear_sent() { sent_.clear(); }
    void fail_send_at(std::optional<std::size_t> index) { fail_send_at_ = index; }
    std::function<aa::core::Result<void>()> on_send{};

    [[nodiscard]] std::size_t sent_count() const noexcept { return sent_.size(); }
    [[nodiscard]] const std::vector<std::byte> &last_sent() const noexcept { return sent_.back(); }
    [[nodiscard]] const std::vector<std::vector<std::byte>> &sent_frames() const noexcept { return sent_; }
    [[nodiscard]] int open_calls() const noexcept { return open_calls_; }
    [[nodiscard]] int close_calls() const noexcept { return close_calls_; }
    [[nodiscard]] bool is_open() const noexcept { return open_; }

  private:
    std::vector<std::vector<std::byte>> inbound_{};
    std::vector<std::vector<std::byte>> sent_{};
    std::optional<std::size_t> fail_send_at_{};
    std::optional<aa::core::CancellationToken> token_{};
    bool open_{false};
    int open_calls_{0};
    int close_calls_{0};
};

// Capturing diagnostics sink (the task-19 redaction boundary output).
class CaptureSink final : public aa::diagnostics::DiagnosticSink {
  public:
    void emit_json(std::string_view redacted_json) override { jsons.emplace_back(redacted_json); }

    [[nodiscard]] bool contains(std::string_view needle) const {
        for (const auto &json : jsons) {
            if (json.find(needle) != std::string::npos) {
                return true;
            }
        }
        return false;
    }

    std::vector<std::string> jsons{};
};

// Records every message the session routes to a channel sink.
class RecordingSink final : public aa::protocol::MessageSink {
  public:
    aa::core::Result<void> on_message(const aa::protocol::MessageView &message) override {
        headers.push_back(message.header);
        payloads.emplace_back(message.payload.begin(), message.payload.end());
        return {};
    }

    std::vector<aa::protocol::MessageHeader> headers{};
    std::vector<std::vector<std::byte>> payloads{};
};

// Deterministic HandshakingCipher double (finding F1 test seam): stands in for
// the real TLS record codec so the session's authentication progression and
// negotiated-cipher framing can be exercised hermetically. Not a wire-format
// claim - the real TLS record format is covered by tests/transport/tls_test.cpp.
// seal/open invert each byte; the handshake becomes active after `handshake_steps`
// step_handshake() calls, emitting one handshake chunk per step.
class FakeHandshakeCipher final : public aa::transport::HandshakingCipher {
  public:
    explicit FakeHandshakeCipher(int handshake_steps = 2) : handshake_steps_(handshake_steps) {}

    aa::core::Result<bool> step_handshake() override {
        ++steps_;
        pending_response_ = true;
        if (steps_ >= handshake_steps_) {
            active_ = true;
        }
        return active_;
    }
    [[nodiscard]] std::vector<std::byte> take_handshake() override {
        if (!pending_response_) {
            return {};
        }
        pending_response_ = false;
        return {std::byte{0xEE}};
    }
    void give_handshake(std::span<const std::byte> bytes) override {
        received_ += bytes.size();
        pending_response_ = true;
    }
    [[nodiscard]] aa::core::Result<std::vector<std::byte>>
    seal(std::span<const std::byte> plaintext) override {
        if (!active_) {
            return aa::Error{aa::ErrorCode::transport_closed};
        }
        std::vector<std::byte> out;
        out.reserve(plaintext.size());
        for (const std::byte b : plaintext) {
            out.push_back(static_cast<std::byte>(~std::to_integer<std::uint8_t>(b)));
        }
        return out;
    }
    [[nodiscard]] aa::core::Result<std::vector<std::byte>>
    open(std::span<const std::byte> record) override {
        if (!active_) {
            return aa::Error{aa::ErrorCode::transport_closed};
        }
        std::vector<std::byte> out;
        out.reserve(record.size());
        for (const std::byte b : record) {
            out.push_back(static_cast<std::byte>(~std::to_integer<std::uint8_t>(b)));
        }
        return out;
    }
    [[nodiscard]] std::size_t record_overhead() const noexcept override { return 0; }
    [[nodiscard]] bool is_active() const noexcept override { return active_; }
    [[nodiscard]] std::size_t received() const noexcept { return received_; }
    // Mirrors TlsRecordCodec::seal()/open() clearing active_ on a failure or a
    // mid-session revoke while the session itself still reports authenticated.
    void deactivate() noexcept { active_ = false; }

  private:
    int handshake_steps_;
    int steps_{0};
    bool active_{false};
    bool pending_response_{false};
    std::size_t received_{0};
};

// ---- frame builders (reuse the project wire codec) ----

// Control-CHANNEL frames (channel 0). The frame kind is SPECIFIC exactly as
// production and pinned AASDK emit it (ControlServiceChannel.cpp sends
// MessageType::SPECIFIC at every send site; conformance D19: 0x03 canonical,
// the 0x07 CONTROL-kind form is ignored by real phone framers).
inline std::vector<std::byte> control_frame(std::vector<std::byte> payload) {
    auto frames = aa::transport::encode_message(
        aa::transport::Message{std::uint8_t{0}, aa::transport::MessageKind::specific,
                               std::move(payload)},
        aa::transport::Encryption::plain, nullptr);
    return frames.value().front();
}

// Post-authentication synthetic phone traffic uses the same reversible test cipher.
inline std::vector<std::byte> encrypted_control_frame(std::vector<std::byte> payload) {
    FakeHandshakeCipher cipher{1};
    (void)cipher.step_handshake();
    return aa::transport::encode_message(
        {0, aa::transport::MessageKind::specific, std::move(payload)},
        aa::transport::Encryption::encrypted, &cipher).value().front();
}

inline std::vector<std::byte> discovery_request_frame() {
    return encrypted_control_frame({std::byte{0x00}, std::byte{0x05}});
}

inline std::vector<std::byte> open_request_frame(std::int32_t service) {
    return encrypted_control_frame(
        aa::protocol::encode(aa::protocol::ChannelOpenRequest{1, aa::protocol::ServiceKey{service}})
            .value());
}

inline std::vector<std::byte> service_frame(std::uint8_t channel, std::vector<std::byte> payload) {
    FakeHandshakeCipher cipher{1};
    (void)cipher.step_handshake();
    auto frames = aa::transport::encode_message(
        aa::transport::Message{channel, aa::transport::MessageKind::specific, std::move(payload)},
        aa::transport::Encryption::encrypted, &cipher);
    return frames.value().front();
}

// The fake phone's AAP authentication control progression: version_response ->
// exchange encapsulated_ssl handshake chunks -> HU sends auth_complete. Drives the
// session over the scripted transport exactly as a real phone would.
template <typename Phone>
void walk_auth(aa::app::WiredSession &session, Phone &transport) {
    transport.push_inbound(
        control_frame(aa::protocol::encode(aa::protocol::VersionResponse{1, 6, 0}).value()));
    (void)session.poll_transport();
    transport.push_inbound(control_frame(
        aa::protocol::encode(aa::protocol::EncapsulatedSsl{{std::byte{0x01}}}).value()));
    (void)session.poll_transport();
}

// ---- service descriptors (video / media audio / input) ----

inline std::vector<aa::protocol::ServiceDescriptor> golden_services() {
    return {
        {aa::protocol::ServiceKey{99}, aa::protocol::ChannelRole::video,
         aa::protocol::VideoConfiguration{{{1280, 720, 30}, {800, 480, 30}}}},
        {aa::protocol::ServiceKey{100}, aa::protocol::ChannelRole::media_audio,
         aa::protocol::AudioConfiguration{{{48000, 16, 2}}}},
        {aa::protocol::ServiceKey{101}, aa::protocol::ChannelRole::input,
         aa::protocol::ButtonConfiguration{{66}}},
    };
}

// A fixed synthetic IDR-shaped video access unit (Annex-B start code + NAL).
inline const std::vector<std::byte> kVideoIdr = {std::byte{0x00}, std::byte{0x00}, std::byte{0x00},
                                                 std::byte{0x01}, std::byte{0x65}, std::byte{0x88}};

// Reads max_unacked (field 2) from a sent media READY (0x8003, the AAP media
// Config message) independently of the encoder, so a test checks the credit
// the phone is actually told. nullopt: not a READY, malformed, or no field.
inline std::optional<std::uint64_t> ready_max_unacked(std::span<const std::byte> payload) {
    if (payload.size() < 2 || payload[0] != std::byte{0x80} || payload[1] != std::byte{0x03}) {
        return std::nullopt;
    }
    std::size_t at = 2;
    const auto varint = [&]() -> std::optional<std::uint64_t> {
        std::uint64_t value = 0;
        for (unsigned shift = 0; shift < 64 && at < payload.size(); shift += 7) {
            const auto byte = std::to_integer<std::uint64_t>(payload[at++]);
            value |= (byte & 0x7fU) << shift;
            if ((byte & 0x80U) == 0) { return value; }
        }
        return std::nullopt;
    };
    std::optional<std::uint64_t> found;
    while (at < payload.size()) {
        const auto key = varint();
        if (!key) { return std::nullopt; }
        switch (*key & 7U) {
        case 0: {
            const auto value = varint();
            if (!value) { return std::nullopt; }
            if ((*key >> 3U) == 2U) { found = value; }
            break;
        }
        case 2: {
            const auto length = varint();
            if (!length || *length > payload.size() - at) { return std::nullopt; }
            at += static_cast<std::size_t>(*length);
            break;
        }
        default: return std::nullopt;
        }
    }
    return found;
}

// 960 stereo 16-bit frames of constant tone (3840 bytes), the router's PCM
// unit for one media_audio submit.
inline std::vector<std::byte> pcm_unit() {
    return std::vector<std::byte>(960UL * 2UL * sizeof(std::int16_t), std::byte{0x40});
}

// ---- real task-25 audio router wiring (when the archive is present) ----
#ifdef AA_WIRED_HAS_AUDIO_ROUTER

// Out-of-band observation block: survives the router that owns the sink.
struct AudioObs final {
    std::uint64_t writes{};
    std::size_t last_bytes{};
};

class RecordingObservedSink final : public aa::audio::detail::ObservedAudioSink {
  public:
    explicit RecordingObservedSink(std::shared_ptr<AudioObs> obs) : obs_(std::move(obs)) {}

    aa::core::Result<void> write(const aa::audio::MixedChunk &chunk) override {
        ++obs_->writes;
        obs_->last_bytes = chunk.pcm.size();
        return {};
    }
    aa::core::Result<void> drain(aa::core::Milliseconds) override { return {}; }
    [[nodiscard]] aa::audio::SinkProbeStats probe_stats() const override { return {}; }
    [[nodiscard]] aa::audio::RenderBarrierStats render_stats() const override { return {}; }

  private:
    std::shared_ptr<AudioObs> obs_;
};

// Forwards each routed media_audio message into the real router and pumps it.
class RouterAudioSink final : public aa::protocol::MessageSink {
  public:
    explicit RouterAudioSink(aa::audio::AudioRouter &router) : router_(router) {}

    aa::core::Result<void> on_message(const aa::protocol::MessageView &message) override {
        if (auto submitted = router_.submit(message); !submitted) {
            return submitted.error();
        }
        return router_.pump();
    }

  private:
    aa::audio::AudioRouter &router_;
};

inline aa::audio::RouterConfig pcm_router_config() {
    aa::audio::RouterConfig config;
    // Uses pulsesink: the only supported production real-time route (pipewiresink is refused, #80).
    config.backend = aa::audio::SinkBackend::pulse;
    config.output_format = aa::audio::AudioFormat{48000, 2, 16};
    for (auto &role : config.roles) {
        role.codec = aa::audio::Codec::pcm;
        role.input_format = aa::audio::AudioFormat{48000, 2, 16};
    }
    return config;
}
#endif

} // namespace wiredtest
