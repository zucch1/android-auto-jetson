// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "Playback.hpp"
#include "../wired_e2e/harness.hpp"
#include "../session/Fakes.hpp"
#include "../../tools/wireless-receiver/ServiceDescription.hpp"

namespace managed {
// Only the link and phone are doubles. Exercise the actual session, control
// codec, A/V negotiation, timestamp stripping and PCM dispatch on both links.
class Replay {
    aa::session::test::MapTrustStore trust_;
    aa::session::test::ManualClock clock_;
    wiredtest::CaptureSink capture_;
    aa::diagnostics::Diagnostics diagnostics_{capture_};
    wiredtest::ScriptedTransport transport_;
    wiredtest::FakeHandshakeCipher* cipher_{};
    std::array<bool, 3> started_{};
    bool video_started_{};
    Playback& playback_;
    aa::app::WiredSession session_;

    bool receive(std::uint8_t channel, Bytes payload) {
        namespace tr = aa::transport;
        transport_.clear_sent();
        capture_.jsons.clear();
        auto frames = tr::encode_message({channel, tr::MessageKind::specific, std::move(payload)},
                                         tr::Encryption::encrypted, cipher_);
        if (!frames) return false;
        for (auto& frame : frames.value()) transport_.push_inbound(std::move(frame));
        auto result = session_.poll_transport();
        return result && result.value();
    }

public:
    Replay(Playback& playback, aa::app::WiredSessionConfig config)
        : playback_(playback), session_({trust_, clock_, diagnostics_}, std::move(config)) {}

    bool start() {
        using aa::session::Event;
        const aa::trust::PhoneIdentity phone{"managed-replay"};
        trust_.set(phone, aa::trust::Decision::approved);
        auto services = aa::wireless_receiver::service_descriptors(
            aa::input::CapabilityDescriptor::bench_defaults());
        std::erase_if(services, [](const auto& service) {
            return service.role == p::ChannelRole::microphone;
        });
        if (!session_.configure(std::move(services))) return false;
        for (auto role : roles) {
            aa::channels::DeferredAvDelivery delivery{};
            delivery.window = playback_.window();
            delivery.submit = [this](const auto& message, auto id) {
                return playback_.submit(message, id);
            };
            if (!session_.register_deferred_av_sink(role, std::move(delivery))) return false;
        }
        if (!session_.register_av_sink(p::ChannelRole::video, playback_.timeline)) return false;
        session_.attach_transport(&transport_);
        auto cipher = std::make_unique<wiredtest::FakeHandshakeCipher>();
        cipher_ = cipher.get();
        session_.attach_cipher(std::move(cipher));
        if (!session_.apply(Event::start_discovery) || !session_.phone_discovered(phone) ||
            !session_.apply(Event::transport_ready)) return false;
        wiredtest::walk_auth(session_, transport_);
        if (!session_.authenticated() || !session_.announce_services()) return false;
        return session_.apply(Event::negotiation_succeeded).has_value();
    }

    // Only advertise READY after OpenAudio has reserved all three windows.
    bool setup() {
        for (std::uint8_t channel = 100; channel <= 102; ++channel)
            if (!receive(channel, p::encode(p::AvSinkSetup{}).value())) return false;
        return true;
    }

    bool stop() {
        bool ok = true;
        for (unsigned i = 0; i < started_.size(); ++i) {
            if (started_[i] && !receive(static_cast<std::uint8_t>(100 + i),
                                        p::encode(p::AvSinkStop{}).value())) ok = false;
            started_[i] = false;
        }
        return ok;
    }

    void pump() {
        playback_.reports();
        playback_.pump();
        playback_.replenish([this](auto id) {
            transport_.clear_sent();
            return session_.complete_av_delivery(id, {}).has_value() && transport_.sent_count() == 1;
        });
    }

    bool focus(unsigned type) {
        return type >= 1 && type <= 4 &&
            receive(0, {std::byte{0}, std::byte{18}, std::byte{8}, static_cast<std::byte>(type)}) &&
            transport_.sent_count() == 0;
    }

    void fail_next_send() {
        session_.fail_next_send_for_test(aa::Error{aa::ErrorCode::transport_io});
    }

    bool decide(p::AudioFocusState state, bool unsolicited) {
        const p::AudioFocusNotification reply{state, unsolicited};
        if (!session_.send_audio_focus(reply)) return false;
        const auto frame = aa::transport::decode_frame(transport_.last_sent());
        if (!frame || frame.value().header.channel != 0) return false;
        const auto opened = cipher_->open(frame.value().payload);
        return opened && opened.value() == p::encode(reply).value();
    }

    bool timing(unsigned role, Id timestamp, unsigned value, Id gap) {
        if (!playback_.timed() || gap > 1'000'000'000 || role < 4 || role > 7) return false;
        if (role == 5 && !playback_.timeline.calibrate(timestamp, value)) return false;
        if (role != 5 && value) return false;
        if (role == 7) playback_.timeline.lighting(timestamp);
        playback_.timeline.advance(gap);
        clock_.set({clock_.now().count + static_cast<std::int64_t>(gap)});
        if (role != 4) return true;
        if (!video_started_) {
            if (!receive(99, p::encode(p::AvSinkSetup{p::AvSinkCodec::h264}).value()) ||
                !receive(99, p::encode(p::AvSinkStart{1, 0}).value())) return false;
            video_started_ = true;
        }
        Bytes bytes(10);
        for (unsigned i = 0; i < 8; ++i)
            bytes[9 - i] = static_cast<std::byte>((timestamp >> (8 * i)) & 255);
        bytes.insert(bytes.end(), wiredtest::kVideoIdr.begin(), wiredtest::kVideoIdr.end());
        return receive(99, std::move(bytes));
    }

    bool step(unsigned role, Id timestamp, unsigned frames, Id gap_ns) {
        if (role < 1 || role > 3 || frames > 2049 ||
            gap_ns > 1'000'000'000) return false;
        clock_.set({clock_.now().count + static_cast<std::int64_t>(gap_ns)});
        playback_.timeline.advance(gap_ns);
        const auto channel = static_cast<std::uint8_t>(99 + role);
        auto& started = started_[role - 1];
        if (!frames) {
            if (!started || !receive(channel, p::encode(p::AvSinkStop{}).value())) return false;
            started = false;
            playback_.finish(role - 1);
            return true;
        }
        if (!started && !receive(channel, p::encode(p::AvSinkStart{1, 0}).value())) return false;
        started = true;
        Bytes bytes(10);
        for (unsigned i = 0; i < 8; ++i)
            bytes[9 - i] = static_cast<std::byte>((timestamp >> (8 * i)) & 255);
        for (unsigned i = 0; i < frames * (role == 1 ? 4 : 2); ++i)
            bytes.push_back(static_cast<std::byte>((i + role + timestamp) & 255));
        return receive(channel, std::move(bytes));
    }
};
} // namespace managed
