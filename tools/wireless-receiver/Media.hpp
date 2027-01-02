// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "ServiceDescription.hpp"
#include <aa/app/AvAudioRegistration.hpp>
#include <aa/app/WirelessLink.hpp>
#include <aa/audio/AudioRenderWorker.hpp>
#include <aa/audio/AudioRouter.hpp>
#include <aa/audio/AudioTelemetry.hpp>
#include <aa/channels/InputSink.hpp>
#include <aa/channels/MicrophoneSink.hpp>
#include <aa/channels/SensorSink.hpp>
#include <aa/config/VideoProfiles.hpp>
#include <aa/diagnostics/Diagnostics.hpp>
#include <aa/diagnostics/StdoutLog.hpp>
#include "../managed_audio.hpp"
#include "../media_playout_options.hpp"
#include "../wired-receiver/VideoOutlet.hpp"
#include <atomic>
#include <chrono>
#include <optional>
#include <cstdio>
#include <string>
#include <string_view>
#include <utility>

namespace aa::wireless_receiver {
inline std::atomic<bool> running{true};

// One line per call, whole: the session, render worker and video release
// threads all log, and fputs + fputc from two threads could interleave.
inline void write_stdout_line(const std::string& line) {
    ::flockfile(stdout);
    std::fputs(line.c_str(), stdout);
    std::fputc('\n', stdout);
    std::fflush(stdout);
    ::funlockfile(stdout);
}

inline void log_line(const std::string& line) {
    if (auto* writer = diagnostics::active_stdout_log.load()) {
        if (writer->submit(line)) { running.store(false); }
        return;
    }
    write_stdout_line(line);
}

// The non-blocking records carry their emission time (emit_ns), as the wired
// receiver's do: the collector admits a late record only by it (#90, #266).
inline void log_media(std::string_view kind, const std::string& json) {
    const auto line = diagnostics::with_emit_ns(json);
    if (auto* writer = diagnostics::active_stdout_log.load()) {
        if (writer->submit_media(kind, line)) { running.store(false); }
        return;
    }
    write_stdout_line(line);
}

inline void log_line_nonblocking(const std::string& json) {
    const auto line = diagnostics::with_emit_ns(json);
    if (auto* writer = diagnostics::active_stdout_log.load()) {
        if (writer->submit_pending(line)) { running.store(false); }
        return;
    }
    write_stdout_line(line);
}

[[nodiscard]] inline std::string audio_ingress_json(const protocol::MessageView& message,
                                                    core::Nanoseconds receiver_input_at) {
    const auto& header = message.header;
    return "{\"event\":\"audio_ingress\",\"role\":" +
           std::to_string(static_cast<unsigned>(header.channel)) + ",\"message_sequence\":" +
           std::to_string(header.sequence) + ",\"peer_timestamp_us\":" +
           std::to_string(header.peer_timestamp_us) + ",\"receiver_input_at_ns\":" +
           std::to_string(receiver_input_at.count) + ",\"dispatch_ns\":" +
           std::to_string(header.timestamp.count) + ",\"link_session\":" +
           std::to_string(message.link_session.value) + "}";
}

[[nodiscard]] inline std::string av_ack_json(const channels::AvObservation& ack) {
    return "{\"event\":\"av_ack\",\"role\":" +
           std::to_string(static_cast<unsigned>(ack.delivery.role)) + ",\"message_sequence\":" +
           std::to_string(ack.message_sequence) + ",\"ack_for\":" + std::to_string(ack.ack_for) +
           ",\"sent_at_ns\":" + std::to_string(ack.at_ns) +
           ",\"error_code\":" + (ack.error ? std::to_string(static_cast<unsigned>(*ack.error)) : "null") +
           ",\"link_session\":" + std::to_string(ack.link_session.value) + "}";
}

[[nodiscard]] inline audio::AudioTelemetryCallbacks audio_telemetry(bool diagnostic_timing = false) {
    audio::AudioTelemetryCallbacks telemetry{log_line, log_media, log_line_nonblocking};
    if (diagnostic_timing) {
        telemetry.on_input = [](const protocol::MessageView& message, core::Nanoseconds at) {
            log_media("audio_ingress", audio_ingress_json(message, at));
        };
    }
    return telemetry;
}

inline void report(const char* operation, ErrorCode code) {
    std::fprintf(stderr, "aa-wireless-receiver: %s: %.*s\n", operation,
        static_cast<int>(to_string(code).size()), to_string(code).data());
}

class DiagnosticOutput final : public diagnostics::DiagnosticSink {
public:
    explicit DiagnosticOutput(bool enabled) : enabled_(enabled) {}
    void emit_json(std::string_view json) override {
        if (enabled_.load(std::memory_order_relaxed)) log_line_nonblocking(diagnostics::diag_event_json(json));
    }
    // Runtime settings (#221, 1.11.0): wireless.diagnostics applies live.
    void set_enabled(bool enabled) noexcept { enabled_.store(enabled, std::memory_order_relaxed); }
    [[nodiscard]] bool enabled() const noexcept { return enabled_.load(std::memory_order_relaxed); }
private:
    std::atomic<bool> enabled_;
};

// #155: wireless catch-up is configurable and defaults to off (0). With
// receiver-arrival timestamps, a normal wireless TCP coalesced burst (e.g.
// 3 x 50 ms chunks within 5 ms) reaches >90 ms placement phase without a sink
// stall and would be trimmed by the former wired 90 ms phase watermark. Both receivers
// keep it off unless explicitly configured (--audio-catch-up-watermark-ms), and
// only on the legacy arrival model (--audio-playout-ms 0).
//
// Credit window + playout (owner decision 2026-11-20): wireless audio plays on
// a steady playout clock `playout_depth` (default 120 ms) behind the arrival
// that anchored each stream, with chunks back to back (audio::PlayoutPolicy),
// and the phone may keep audio::kWirelessCreditWindow chunks unacknowledged.
// Zero restores the arrival model.
//
// #230 (owner rule 2026-11-23: audio must not drop sound on either transport):
// the playout is lossless, as on wired (#228). A Wi-Fi burst deepens the buffer
// instead of being shed or trimmed, nothing is padded before an underrun, and
// the excess drains by playing at most 0.5% (1%) fast. pcm_router_config() sets
// it; the video hold follows the deeper offset up to kLosslessVideoHoldCap.
[[nodiscard]] inline audio::RouterConfig audio_config(
    audio::SinkBackend backend = audio::SinkBackend::pulse,
    core::Nanoseconds catch_up_watermark = core::Nanoseconds{0},
    core::Nanoseconds playout_depth = audio::kWirelessPlayoutDepth,
    bool adaptive = true) {
    auto config = audio::pcm_router_config(backend, audio_telemetry(), playout_depth, catch_up_watermark);
    config.playout.adaptive_media = adaptive && playout_depth == audio::kWirelessPlayoutDepth;
    return config;
}

// Video presentation delay (credit window + playout, 2026-11-20): with a fixed
// --video-delay-ms N it is N; with the default "match" this is only the hold
// used before the first playout audio write (the configured depth) - after
// it the hold follows the audio playout offset (match_video_to_audio).
[[nodiscard]] inline std::chrono::milliseconds video_delay(std::optional<std::int64_t> video_delay_ms,
                                                           std::int64_t audio_playout_ms) {
    return aa::tools::video_delay(video_delay_ms, audio_playout_ms);
}

// The media endpoints outlive every per-link session; callbacks resolve the
// current session instead of capturing an address that recovery can invalidate.
struct Media final {
    wired_receiver::VideoOutlet video;
    // One of them: AA's own sound output, or infotainment in managed mode.
    audio::AudioRenderWorker* audio{};
    tools::ManagedAudio* managed_audio{};
    channels::InputSink input;
    input::CapabilityDescriptor capabilities{input::CapabilityDescriptor::bench_defaults()};
    std::function<core::Result<void>(protocol::ChannelRole, std::vector<std::byte>)> send;
    channels::SensorSink sensors{capabilities, [this](std::vector<std::byte> payload) {
        return send(protocol::ChannelRole::sensors, std::move(payload));
    }};
    channels::MicrophoneSink microphone{[this](std::vector<std::byte> payload) {
        return send(protocol::ChannelRole::microphone, std::move(payload));
    }};
    std::uint32_t video_max_unacked{aa::tools::kWirelessVideoCreditWindow};
    explicit Media(audio::AudioRenderWorker& audio_worker,
                   std::uint32_t video_credit_window = aa::tools::kWirelessVideoCreditWindow,
                   bool diagnostic_timing = false)
        : Media(&audio_worker, nullptr, video_credit_window, diagnostic_timing) {}
    explicit Media(tools::ManagedAudio& handoff,
                   std::uint32_t video_credit_window = aa::tools::kWirelessVideoCreditWindow,
                   bool diagnostic_timing = false)
        : Media(nullptr, &handoff, video_credit_window, diagnostic_timing) {}
    app::WirelessLink::Config config(
        std::vector<protocol::VideoProfile> profiles = aa::config::default_video_profiles()) {
        using protocol::ChannelRole;
        app::WirelessLink::Config config;
        config.session.input_enabled = true;
        if (diagnostic_timing_) {
            config.session.on_av_ack = [](const channels::AvObservation& ack) {
                log_media(ack.delivery.role == ChannelRole::video ? "video_ack" : "audio_ack",
                          av_ack_json(ack));
            };
        }
        config.session.input = capabilities;
        config.session.on_video_start = [this] { return video.request_startup_idr(); };
        if (managed_audio) {
            config.session.on_audio_focus = [this](auto type) { return managed_audio->phone_focus(type); };
        }
        config.services = service_descriptors(capabilities, std::move(profiles));
        config.sinks = {{ChannelRole::input, &input}, {ChannelRole::sensors, &sensors},
            {ChannelRole::microphone, &microphone}};
        return config;
    }
    core::Result<void> bind(app::WiredSession& session) {
        if (managed_audio) {
            if (auto done = session.register_av_sink(protocol::ChannelRole::video, video, video_max_unacked); !done)
                return done;
            return managed_audio->register_sinks(session);
        }
        audio->begin_session();
        return app::register_av_sinks(session, video, *audio, video_max_unacked);
    }
    // Sound needs the session's thread soon: the phone may get a credit back,
    // or, in managed mode, an old endpoint is retiring while the next link comes up.
    [[nodiscard]] bool audio_pending() const {
        return managed_audio ? managed_audio->pending() : audio->outstanding() != 0;
    }
private:
    Media(audio::AudioRenderWorker* worker, tools::ManagedAudio* handoff,
          std::uint32_t video_credit_window, bool diagnostic_timing)
        : video(log_line_nonblocking, log_media, diagnostic_timing), audio(worker), managed_audio(handoff),
          video_max_unacked(video_credit_window), diagnostic_timing_(diagnostic_timing) {}
    bool diagnostic_timing_;
};
} // namespace aa::wireless_receiver
