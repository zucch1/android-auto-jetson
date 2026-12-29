// SPDX-License-Identifier: GPL-3.0-or-later
#include "../../src/audio/AudioSinkFactory.hpp"
#include "../../tools/wireless-receiver/Media.hpp"
#include "../session/Fakes.hpp"
#include "../video_socket/pair.hpp"
#include "../wired_e2e/harness.hpp"

#include <aa/app/AvAudioRegistration.hpp>
#include <aa/app/WiredSession.hpp>
#include <aa/audio/AudioRenderWorker.hpp>
#include <aa/audio/AudioTelemetry.hpp>
#include <aa/diagnostics/Diagnostics.hpp>
#include <aa/diagnostics/StdoutLog.hpp>
#include <aa/protocol/Messages.hpp>
#include <aa/transport/Framing.hpp>

#include <gtest/gtest.h>

#include <deque>
#include <optional>
#include <array>
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <numeric>
#include <future>
#include <iostream>
#include <regex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {

namespace app = aa::app;
namespace audio = aa::audio;
namespace diag = aa::diagnostics;
namespace ipc = aa::ipc;
namespace proto = aa::protocol;
namespace ss = aa::session;
namespace tr = aa::transport;
namespace wr = aa::wireless_receiver;

std::vector<std::byte> av_data_message(std::uint64_t peer_timestamp,
                                       const std::vector<std::byte>& media) {
    std::vector<std::byte> payload{std::byte{0}, std::byte{0}};
    for (int shift = 56; shift >= 0; shift -= 8) {
        payload.push_back(static_cast<std::byte>((peer_timestamp >> shift) & 0xffU));
    }
    payload.insert(payload.end(), media.begin(), media.end());
    return payload;
}

// 9600 bytes = 2400 stereo 16-bit PCM frames (50 ms at 48 kHz), sized so three
// concurrent chunks exceed AudioRenderWorker's 19200-byte per-slot envelope and
// trigger deferred credit waiting while a sink write is held.
std::vector<std::byte> pcm_50ms() {
    return std::vector<std::byte>(9600, std::byte{0x40});
}

struct SinkGate final {
    std::mutex mutex;
    std::condition_variable cv;
    std::size_t block_write_index{0};
    bool released{false};
    bool fail_first_write{false};
    std::size_t fail_write_index{0};
    std::size_t writes_entered{0};
    std::size_t writes_completed{0};
    std::size_t sinks_opened{0};
    std::size_t sinks_destroyed{0};
    std::vector<std::thread::id> write_threads;
    std::vector<std::vector<std::byte>> pcm;
    std::vector<aa::core::Nanoseconds> timestamps;

    void release() {
        std::lock_guard lock(mutex);
        released = true;
        cv.notify_all();
    }

    bool wait_entered(std::size_t count,
                      std::chrono::milliseconds timeout = std::chrono::seconds{2}) {
        std::unique_lock lock(mutex);
        return cv.wait_for(lock, timeout, [&] { return writes_entered >= count; });
    }
};

class GatedAudioSink final : public audio::detail::ObservedAudioSink {
public:
    explicit GatedAudioSink(std::shared_ptr<SinkGate> gate) : gate_(std::move(gate)) {}

    ~GatedAudioSink() override {
        std::lock_guard lock(gate_->mutex);
        ++gate_->sinks_destroyed;
        gate_->cv.notify_all();
    }

    aa::core::Result<void> write(const audio::MixedChunk& chunk) override {
        std::unique_lock lock(gate_->mutex);
        const std::size_t index = ++gate_->writes_entered;
        gate_->write_threads.push_back(std::this_thread::get_id());
        gate_->pcm.emplace_back(chunk.pcm.begin(), chunk.pcm.end());
        gate_->timestamps.push_back(chunk.timestamp);
        gate_->cv.notify_all();

        if (index == gate_->block_write_index) {
            if (!gate_->cv.wait_for(lock, std::chrono::seconds{5},
                                    [&] { return gate_->released; })) {
                return aa::Error{aa::ErrorCode::timeout};
            }
        }
        if ((index == 1 && gate_->fail_first_write) ||
            (gate_->fail_write_index != 0 && index == gate_->fail_write_index)) {
            return aa::Error{aa::ErrorCode::timeout};
        }
        ++gate_->writes_completed;
        gate_->cv.notify_all();
        return {};
    }

    aa::core::Result<void> drain(aa::core::Milliseconds) override { return {}; }
    [[nodiscard]] audio::SinkProbeStats probe_stats() const override { return {}; }
    [[nodiscard]] audio::RenderBarrierStats render_stats() const override { return {}; }

private:
    std::shared_ptr<SinkGate> gate_;
};

audio::AudioRenderWorker::OpenRouter fake_router(const std::shared_ptr<SinkGate>& gate) {
    return [gate](const audio::RouterConfig& config) {
        {
            std::lock_guard lock(gate->mutex);
            ++gate->sinks_opened;
            gate->cv.notify_all();
        }
        return audio::detail::open_router_with_sink_for_test(
            config, std::make_unique<GatedAudioSink>(gate));
    };
}

struct StdoutCapture final {
    bool active{false};
    StdoutCapture() {
        testing::internal::CaptureStdout();
        active = true;
    }
    ~StdoutCapture() {
        if (active) {
            (void)testing::internal::GetCapturedStdout();
        }
    }
    std::string stop() {
        active = false;
        return testing::internal::GetCapturedStdout();
    }
    StdoutCapture(const StdoutCapture&) = delete;
    StdoutCapture& operator=(const StdoutCapture&) = delete;
};

struct SessionHarness final {
    ss::test::MapTrustStore trust;
    ss::test::ManualClock clock;
    wiredtest::CaptureSink diag_capture;
    diag::Diagnostics diagnostics{diag_capture};
    wiredtest::ScriptedTransport transport;
    app::WiredSession session;
    wiredtest::FakeHandshakeCipher* cipher{nullptr};

    explicit SessionHarness(app::WiredSessionConfig config = {})
        : session({trust, clock, diagnostics}, std::move(config)) {}

    void start(wr::Media& media) {
        const aa::trust::PhoneIdentity phone{"wireless-test-phone"};
        trust.set(phone, aa::trust::Decision::approved);
        ASSERT_TRUE(session.configure(media.config().services));
        ASSERT_TRUE(media.bind(session));
        session.attach_transport(&transport);
        auto owned = std::make_unique<wiredtest::FakeHandshakeCipher>();
        cipher = owned.get();
        session.attach_cipher(std::move(owned));
        ASSERT_TRUE(session.apply(ss::Event::start_discovery));
        ASSERT_TRUE(session.phone_discovered(phone));
        ASSERT_TRUE(session.apply(ss::Event::transport_ready));
        wiredtest::walk_auth(session, transport);
        ASSERT_TRUE(session.authenticated());
        ASSERT_TRUE(session.announce_services());

        for (const std::int32_t service : {99, 100, 101, 102, 104}) {
            transport.push_inbound(wiredtest::open_request_frame(service));
            ASSERT_TRUE(session.poll_transport());
        }
        ASSERT_TRUE(session.apply(ss::Event::negotiation_succeeded));
        ASSERT_EQ(session.state(), ss::State::active);

        ASSERT_TRUE(send_service(99, proto::encode(proto::AvSinkSetup{proto::AvSinkCodec::h264}).value()));
        ASSERT_TRUE(send_service(99, proto::encode(proto::AvSinkStart{1, 0}).value()));
        ASSERT_TRUE(send_service(100, proto::encode(proto::AvSinkSetup{}).value()));
        ASSERT_TRUE(send_service(100, proto::encode(proto::AvSinkStart{-7, 0}).value()));
    }

    aa::core::Result<bool> send_service(std::uint8_t channel, std::vector<std::byte> payload) {
        auto frames = tr::encode_message({channel, tr::MessageKind::specific, std::move(payload)},
                                         tr::Encryption::encrypted, cipher);
        if (!frames) {
            return frames.error();
        }
        for (auto& frame : frames.value()) {
            transport.push_inbound(std::move(frame));
        }
        return session.poll_transport();
    }

    std::size_t count_acks(std::size_t from_index, std::uint8_t channel, std::int32_t session_id) const {
        return count_payload(from_index, channel, proto::encode_av_sink_ack(session_id).value());
    }

    std::size_t count_payload(std::size_t from_index, std::uint8_t channel,
                              const std::vector<std::byte>& expected) const {
        const auto all = payloads(from_index, channel);
        return static_cast<std::size_t>(std::count(all.begin(), all.end(), expected));
    }

    // Every decrypted payload sent on `channel` from `from_index`, in send order.
    std::vector<std::vector<std::byte>> payloads(std::size_t from_index, std::uint8_t channel) const {
        std::vector<std::vector<std::byte>> out;
        const auto& sent = transport.sent_frames();
        for (std::size_t i = from_index; i < sent.size(); ++i) {
            const auto frame = tr::decode_frame(sent[i]);
            if (!frame || frame.value().header.channel != channel) {
                continue;
            }
            if (auto plain = cipher->open(frame.value().payload)) {
                out.push_back(std::move(plain).value());
            }
        }
        return out;
    }

    std::size_t count_ping_responses(std::size_t from_index, std::int64_t timestamp) const {
        std::size_t count = 0;
        const auto& sent = transport.sent_frames();
        for (std::size_t i = from_index; i < sent.size(); ++i) {
            const auto frame = tr::decode_frame(sent[i]);
            if (!frame || frame.value().header.channel != 0) {
                continue;
            }
            std::vector<std::byte> plain;
            if (frame.value().header.encryption == tr::Encryption::encrypted) {
                const auto opened = cipher->open(frame.value().payload);
                if (!opened) {
                    continue;
                }
                plain = opened.value();
            } else {
                plain = frame.value().payload;
            }
            const auto ping = proto::decode_ping_response(plain);
            if (ping && ping.value().timestamp == timestamp) {
                ++count;
            }
        }
        return count;
    }
};

std::vector<std::string> split_lines(const std::string& text) {
    std::vector<std::string> lines;
    std::istringstream stream(text);
    std::string line;
    while (std::getline(stream, line)) {
        if (!line.empty()) {
            lines.push_back(line);
        }
    }
    return lines;
}

// The #182 drift rules (lossless off), wireless's default before #230. No
// receiver flag selects them any more, but stop-and-wait credit accounting, the
// 250 ms credit-wait bypass and cancel-on-stop are still what the router and
// worker do without lossless playout (and, for a cancel, what a lossless stop
// falls back to without room), so the tests of those paths keep them. Lossless
// wireless: WirelessConfigIsLossless and the Lossless* tests below.
[[nodiscard]] audio::RouterConfig wireless_drift_rules_config() {
    auto config = wr::audio_config(audio::SinkBackend::pulse);
    config.playout.lossless = false;
    return config;
}

// #230 (owner rule 2026-11-23: audio must not drop sound on either transport):
// wireless plays lossless like wired, at its own 120 ms depth, with the drift
// policy enabled (playout requires it) but never trimming, and catch-up off.
TEST(WirelessAudioWorker, WirelessConfigIsLossless) {
    const auto config = wr::audio_config(audio::SinkBackend::pulse);
    EXPECT_TRUE(config.playout.enabled);
    EXPECT_TRUE(config.playout.lossless);
    EXPECT_TRUE(config.playout.adaptive_media);
    EXPECT_FALSE(wr::audio_config(audio::SinkBackend::pulse, {}, audio::kWirelessPlayoutDepth,
                                  false).playout.adaptive_media);
    EXPECT_FALSE(audio::pcm_router_config().playout.adaptive_media);
    EXPECT_EQ(config.playout.depth, audio::kWirelessPlayoutDepth);
    EXPECT_EQ(config.playout.emergency_backlog, aa::core::Nanoseconds{2'000'000'000LL});
    EXPECT_TRUE(config.live_pcm_drift.enabled);
    EXPECT_EQ(config.live_pcm_drift.catch_up_watermark, aa::core::Nanoseconds{0});
    // The worker reports it, so the video hold may follow it to the lossless cap.
    auto gate = std::make_shared<SinkGate>();
    audio::AudioRenderWorker worker{config, {}, fake_router(gate),
                                    audio::AudioRenderWorker::monotonic_now,
                                    audio::AudioRenderWorker::kDefaultAckReleaseDrainTimeout,
                                    audio::AudioCreditPolicy{audio::kWirelessCreditWindow}};
    EXPECT_TRUE(worker.lossless());
    worker.stop();
    (void)worker.finish();
    // Its media_timing record carries the lossless fields.
    audio::MediaTimingContext context;
    context.playout_target = config.playout.depth;
    context.lossless = true;
    EXPECT_NE(audio::media_timing_json({}, context).find("\"frames_compressed\":0,\"frames_stretched\":0,"
                                                         "\"playout_overflows\":0,\"frames_overflowed\":0"),
              std::string::npos);
    // The arrival model (--audio-playout-ms 0) is still there to opt into.
    EXPECT_FALSE(wr::audio_config(audio::SinkBackend::pulse, aa::core::Nanoseconds{0},
                                  aa::core::Nanoseconds{0}).playout.enabled);
}

TEST(WirelessAudioWorker, StalledSinkDoesNotBlockSessionThreadOrIngress) {
    auto gate = std::make_shared<SinkGate>();
    gate->block_write_index = 1;

    audio::AudioRenderWorker audio{wireless_drift_rules_config(),
                                   wr::audio_telemetry(), fake_router(gate)};
    ASSERT_TRUE(audio.ready());

    wr::Media media{audio};
    auto video_pair = videotest::make_pair(ipc::NegotiatedLimits{});
    ASSERT_TRUE(video_pair);
    media.video.install(std::move(video_pair.value().producer));

    SessionHarness h;
    ASSERT_NO_FATAL_FAILURE(h.start(media));
    const std::size_t ack_baseline = h.transport.sent_count();

    // Audio chunk 1 is submitted to the worker and blocks inside SinkGate::write on
    // the render worker thread; poll_transport() must return without waiting for write().
    const auto session_thread = std::this_thread::get_id();
    const auto t0 = std::chrono::steady_clock::now();
    ASSERT_TRUE(h.send_service(100, av_data_message(1'000'000'000ULL, pcm_50ms())));
    EXPECT_LT(std::chrono::steady_clock::now() - t0, std::chrono::milliseconds{250});

    ASSERT_TRUE(gate->wait_entered(1));
    {
        std::lock_guard lock(gate->mutex);
        ASSERT_EQ(gate->write_threads.size(), 1U);
        EXPECT_NE(gate->write_threads.front(), session_thread);
        EXPECT_EQ(gate->writes_completed, 0U);
    }

    // Admission ACK 1 completes while write 1 is blocked on the worker thread.
    ASSERT_TRUE(app::service_audio_completions(h.session, audio));
    EXPECT_EQ(h.count_acks(ack_baseline, 100, -7), 1U);

    // While audio write 1 stays blocked on the worker thread:
    // 1) Control ping still replies immediately on the session thread.
    // 2) Video IDR still traverses VideoOutlet -> VideoConsumer without blocking.
    // 3) Chunk 2 fits the remaining reservation envelope and ACKs; chunk 3 exceeds
    //    the 19200-byte envelope and has its credit deferred until write 1 completes.
    const std::size_t ping_baseline = h.transport.sent_count();
    const auto ping = proto::encode(proto::PingRequest{424242, false, {std::byte{0x11}}});
    ASSERT_TRUE(ping);
    ASSERT_TRUE(h.send_service(0, ping.value()));
    EXPECT_EQ(h.count_ping_responses(ping_baseline, 424242), 1U);

    ASSERT_TRUE(h.send_service(99, av_data_message(1'050'000'000ULL, wiredtest::kVideoIdr)));
    const auto received_video = video_pair.value().consumer.receive(aa::core::Milliseconds{1000});
    ASSERT_TRUE(received_video);
    EXPECT_EQ(received_video.value(), ipc::ReceiveStatus::complete);
    EXPECT_EQ(video_pair.value().consumer.access_unit().payload.size(), wiredtest::kVideoIdr.size());

    ASSERT_TRUE(h.send_service(100, av_data_message(1'050'000'000ULL, pcm_50ms())));
    ASSERT_TRUE(app::service_audio_completions(h.session, audio));
    EXPECT_EQ(h.count_acks(ack_baseline, 100, -7), 2U);

    ASSERT_TRUE(h.send_service(100, av_data_message(1'100'000'000ULL, pcm_50ms())));
    ASSERT_TRUE(app::service_audio_completions(h.session, audio));
    // Credit for chunk 3 remains deferred until chunk 1 clears the sink.
    EXPECT_EQ(h.count_acks(ack_baseline, 100, -7), 2U);

    gate->release();
    ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
    ASSERT_TRUE(app::service_audio_completions(h.session, audio));
    EXPECT_EQ(h.count_acks(ack_baseline, 100, -7), 3U);

    {
        std::lock_guard lock(gate->mutex);
        EXPECT_EQ(gate->writes_entered, 3U);
        EXPECT_EQ(gate->writes_completed, 3U);
        ASSERT_EQ(gate->pcm.size(), 3U);
        EXPECT_EQ(gate->pcm[0].size(), 9600U);
        EXPECT_GT(gate->pcm[1].size(), 0U);
        EXPECT_LE(gate->pcm[1].size(), 9600U);
        EXPECT_GT(gate->pcm[2].size(), 0U);
        EXPECT_LE(gate->pcm[2].size(), 9600U);
    }

    audio.stop();
    EXPECT_TRUE(audio.finish());
}

TEST(WirelessAudioWorker, StallBypassTriggersAndReopensOnWriteError) {
    wr::running.store(true);
    auto gate = std::make_shared<SinkGate>();
    gate->block_write_index = 1;
    gate->fail_first_write = true;

    std::string output;
    bool ready_ok = false;
    bool entered_ok = false;
    bool send1_ok = false;
    bool svc1_ok = false;
    bool send2_ok = false;
    bool svc2_ok = false;
    bool send3_ok = false;
    bool svc3_ok = false;
    bool svc_bypass_ok = false;
    bool idle1_ok = false;
    bool no_failure = false;
    bool send4_ok = false;
    bool idle2_ok = false;
    bool svc4_ok = false;
    bool finish_ok = false;
    std::size_t acks_at_bypass = 0;
    std::size_t acks_after_resume = 0;
    std::size_t ack_baseline = 0;
    std::optional<audio::AudioAccount> account;

    {
        StdoutCapture capture;
        diag::StdoutLogScope logging{wr::running};
        audio::AudioRenderWorker audio{
            wireless_drift_rules_config(), wr::audio_telemetry(),
            fake_router(gate)};
        ready_ok = audio.ready().has_value();
        if (ready_ok) {
            audio::log_sink_selected(audio.sink_report(), "open", wr::audio_telemetry());
            wr::Media media{audio};
            SessionHarness h;
            h.start(media);
            ack_baseline = h.transport.sent_count();

            // Chunks 1 & 2 fill the 19200-byte reservation envelope while chunk 1 blocks in write();
            // chunk 3 exceeds the envelope so its credit is held in deferred_.
            send1_ok = h.send_service(100, av_data_message(1'000'000'000ULL, pcm_50ms())).has_value();
            svc1_ok = app::service_audio_completions(h.session, audio).has_value();
            entered_ok = gate->wait_entered(1);
            send2_ok = h.send_service(100, av_data_message(1'050'000'000ULL, pcm_50ms())).has_value();
            svc2_ok = app::service_audio_completions(h.session, audio).has_value();
            send3_ok = h.send_service(100, av_data_message(1'100'000'000ULL, pcm_50ms())).has_value();
            svc3_ok = app::service_audio_completions(h.session, audio).has_value();

            // Wait past kStallBypassAfterNs (250 ms) on a bounded CV predicate before pumping completions.
            {
                std::unique_lock lock(gate->mutex);
                (void)gate->cv.wait_for(lock, std::chrono::milliseconds{275}, [] { return false; });
            }
            svc_bypass_ok = app::service_audio_completions(h.session, audio).has_value();
            acks_at_bypass = h.count_acks(ack_baseline, 100, -7);

            // Fail the stalled first write -> worker reopens a healthy sink and clears failure.
            gate->release();
            idle1_ok = audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2});
            no_failure = !audio.failure().has_value();

            // Subsequent audio renders normally on the reopened sink.
            send4_ok = h.send_service(100, av_data_message(1'500'000'000ULL, pcm_50ms())).has_value();
            idle2_ok = audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2});
            svc4_ok = app::service_audio_completions(h.session, audio).has_value();
            acks_after_resume = h.count_acks(ack_baseline, 100, -7);
        }
        audio.stop();
        finish_ok = audio.finish().has_value();
        account = audio.final_account();
        logging.log.finish();
        output = capture.stop();
    }

    // Four packets of 2400 frames were accepted. Each was decoded, by either
    // route, or counted as never decoded; the failed write's frames are discarded.
    ASSERT_TRUE(account);
    const auto& sound = account->stats;
    EXPECT_EQ(sound.frames_decoded + 2400U * sound.chunks_undecoded, 4U * 2400U);
    EXPECT_GE(sound.frames_discarded, 240U);
    EXPECT_EQ(sound.frames_decoded, sound.frames_retained + sound.frames_trimmed + sound.frames_discarded);
    EXPECT_FALSE(account->tail_known) << "the first sink failed";

    EXPECT_TRUE(ready_ok);
    EXPECT_TRUE(entered_ok);
    EXPECT_TRUE(send1_ok);
    EXPECT_TRUE(svc1_ok);
    EXPECT_TRUE(send2_ok);
    EXPECT_TRUE(svc2_ok);
    EXPECT_TRUE(send3_ok);
    EXPECT_TRUE(svc3_ok);
    EXPECT_TRUE(svc_bypass_ok);
    EXPECT_EQ(acks_at_bypass, 3U) << output;
    EXPECT_TRUE(idle1_ok);
    EXPECT_TRUE(no_failure);
    EXPECT_TRUE(send4_ok);
    EXPECT_TRUE(idle2_ok);
    EXPECT_TRUE(svc4_ok);
    EXPECT_EQ(acks_after_resume, 4U) << output;
    EXPECT_TRUE(finish_ok);

    {
        std::lock_guard lock(gate->mutex);
        EXPECT_GE(gate->sinks_opened, 2U);
        EXPECT_GE(gate->sinks_destroyed, 2U);
        EXPECT_GE(gate->writes_completed, 1U);
    }

    EXPECT_NE(output.find("\"event\":\"audio_sink_selected\",\"origin\":\"open\""),
              std::string::npos) << output;
    EXPECT_NE(output.find("\"event\":\"audio_stall_bypass\",\"phase\":\"begin\",\"trigger\":\"credit_wait\""),
              std::string::npos) << output;
    EXPECT_NE(output.find("\"event\":\"audio_sink_selected\",\"origin\":\"reopen\""),
              std::string::npos) << output;
    EXPECT_NE(output.find("\"event\":\"audio_stall_bypass\",\"phase\":\"end\""),
              std::string::npos) << output;
    EXPECT_NE(output.find("\"outcome\":\"sink_reopened\""), std::string::npos) << output;
}

TEST(WirelessAudioWorker, TelemetryEventParityWithCollectorAndSmokeContracts) {
    wr::running.store(true);

    // 1. Verify wireless router configuration matches wired live-PCM drift + backend contract,
    //    with catch-up configurable and off by default (#155).
    const auto cfg = wr::audio_config(audio::SinkBackend::pulse);
    EXPECT_EQ(cfg.backend, audio::SinkBackend::pulse);
    EXPECT_TRUE(cfg.live_pcm_drift.enabled);
    EXPECT_EQ(cfg.live_pcm_drift.catch_up_watermark, aa::core::Nanoseconds{0});
    EXPECT_TRUE(static_cast<bool>(cfg.on_write_completed));
    // Credit window + playout: the production default plays on the playout
    // clock; catch-up is only reachable on the arrival model (playout 0).
    EXPECT_TRUE(cfg.playout.enabled);
    EXPECT_EQ(cfg.playout.depth, audio::kWirelessPlayoutDepth);
    const auto catch_up_cfg = wr::audio_config(audio::SinkBackend::pulse,
                                               aa::core::Nanoseconds{90'000'000}, aa::core::Nanoseconds{0});
    EXPECT_EQ(catch_up_cfg.live_pcm_drift.catch_up_watermark, aa::core::Nanoseconds{90'000'000});
    EXPECT_FALSE(catch_up_cfg.playout.enabled);

    // 2. Verify DiagnosticOutput emits {"event":"diag",...} and worker emits exact audio JSON events.
    auto gate = std::make_shared<SinkGate>();
    std::string output;
    bool ready_ok = false;
    bool send1_ok = false;
    bool svc1_ok = false;
    bool send2_ok = false;
    bool idle_ok = false;
    bool svc2_ok = false;
    bool finish_ok = false;
    {
        StdoutCapture capture;
        diag::StdoutLogScope logging{wr::running};
        wr::DiagnosticOutput diag_out{true};
        diag_out.emit_json(
            "{\"kind\":\"session_state_changed\",\"mono_ns\":10,\"to_state\":\"active\"}");

        audio::AudioRenderWorker audio{
            wr::audio_config(audio::SinkBackend::pulse), wr::audio_telemetry(),
            fake_router(gate)};
        ready_ok = audio.ready().has_value();
        if (ready_ok) {
            audio::log_sink_selected(audio.sink_report(), "open", wr::audio_telemetry());

            wr::Media media{audio};
            SessionHarness h;
            h.start(media);
            send1_ok = h.send_service(100, av_data_message(1'000'000'000ULL, wiredtest::pcm_unit())).has_value();
            svc1_ok = app::service_audio_completions(h.session, audio).has_value();
            send2_ok = h.send_service(100, av_data_message(1'020'000'000ULL, wiredtest::pcm_unit())).has_value();
            idle_ok = audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2});
            svc2_ok = app::service_audio_completions(h.session, audio).has_value();
        }
        audio.stop();
        finish_ok = audio.finish().has_value();
        logging.log.finish();
        output = capture.stop();
    }

    EXPECT_TRUE(ready_ok);
    EXPECT_TRUE(send1_ok);
    EXPECT_TRUE(svc1_ok);
    EXPECT_TRUE(send2_ok);
    EXPECT_TRUE(idle_ok);
    EXPECT_TRUE(svc2_ok);
    EXPECT_TRUE(finish_ok);

    const auto lines = split_lines(output);
    ASSERT_FALSE(lines.empty());
    for (const auto& line : lines) {
        ASSERT_EQ(line.front(), '{') << line;
        ASSERT_EQ(line.back(), '}') << line;
    }

    EXPECT_NE(output.find(
                  "{\"event\":\"diag\",\"kind\":\"session_state_changed\",\"mono_ns\":10,\"to_state\":\"active\",\"emit_ns\":"),
              std::string::npos) << output;
    EXPECT_NE(output.find(
                  "{\"event\":\"audio_sink_selected\",\"origin\":\"open\",\"requested\":\"pulse\","),
              std::string::npos) << output;
    EXPECT_NE(output.find(
                  "\"event\":\"audio_write_completed\",\"scheduled_ns\":"),
              std::string::npos) << output;
    EXPECT_NE(output.find("\"scheduled_end_ns\":"), std::string::npos) << output;
    EXPECT_NE(output.find("\"completed_ns\":"), std::string::npos) << output;
    EXPECT_NE(output.find("\"presented_ns\":null,\"playback_slot_absence\":\"unavailable\",\"emit_ns\":"),
              std::string::npos) << output;
    EXPECT_NE(output.find("{\"event\":\"audio_chunks\",\"count\":"),
              std::string::npos) << output;
    EXPECT_NE(output.find("{\"event\":\"media_timing\",\"audio_scheduling_skew_ms\":"),
              std::string::npos) << output;
    EXPECT_NE(output.find(",\"audio_latency_ms\":"), std::string::npos) << output;

    // 3. Direct parity check for populated presented_ns and #155 catch-up telemetry seam.
    audio::WriteCompletion sample{};
    sample.scheduled = aa::core::Nanoseconds{1000};
    sample.scheduled_end = aa::core::Nanoseconds{21000};
    sample.completed = aa::core::Nanoseconds{20500};
    sample.presented = aa::core::Nanoseconds{22000};
    EXPECT_EQ(
        audio::audio_write_completed_json(sample),
        "{\"event\":\"audio_write_completed\",\"scheduled_ns\":1000,"
        "\"scheduled_end_ns\":21000,\"completed_ns\":20500,"
        "\"presented_ns\":22000,\"playback_slot_absence\":null}");
    // Window 8 lost 31.8 s to trims and played 32.1 s of gap silence, but only
    // the 10.6 s caught up was ever logged: media_timing carries the router's
    // cumulative loss and silence so a live window shows them directly.
    audio::RouterStats timing{};
    timing.max_completion_skew = aa::core::Nanoseconds{2'000'000};
    timing.max_path_latency = aa::core::Nanoseconds{5'500'000};
    timing.frames_decoded = 11'534'336;
    timing.frames_trimmed = 1'526'736;
    timing.frames_caught_up = 509'856;
    timing.frames_silence = 1'542'356;
    timing.frames_idle_skipped = 17'675;
    EXPECT_EQ(
        audio::media_timing_json(timing),
        "{\"event\":\"media_timing\",\"audio_scheduling_skew_ms\":2,"
        "\"audio_latency_ms\":5.5,\"frames_decoded\":11534336,\"frames_trimmed\":1526736,"
        "\"frames_caught_up\":509856,\"frames_silence\":1542356,\"frames_skipped\":0,"
        "\"frames_idle_skipped\":17675,\"sink_reopens\":0}");
    // Wireless playout: the buffer target, depth, underruns and the credit
    // window the phone actually used, over every sink route.
    timing.frames_skipped = 4800;
    timing.playout_depth = aa::core::Nanoseconds{118'500'000};
    timing.playout_depth_min = aa::core::Nanoseconds{61'000'000};
    timing.playout_depth_max = aa::core::Nanoseconds{124'000'000};
    timing.playout_offset = aa::core::Nanoseconds{121'000'000};
    timing.playout_underruns = 1;
    timing.playout_anchors = 2;
    timing.frames_padded = 240;
    timing.playout_resumes = 1;
    timing.playout_reported_offset = aa::core::Nanoseconds{119'000'000};
    timing.frames_shed = 96;
    timing.playout_shed_residual_chunks = 2;
    timing.playout_shed_residual_peak = aa::core::Nanoseconds{75'000'000};
    timing.max_arrival_burst = 3;
    audio::MediaTimingContext context;
    context.sink_reopens = 1;
    context.playout_target = aa::core::Nanoseconds{120'000'000};
    context.credit_window = 4;
    context.max_unacked_held = 3;
    EXPECT_EQ(
        audio::media_timing_json(timing, context),
        "{\"event\":\"media_timing\",\"audio_scheduling_skew_ms\":2,"
        "\"audio_latency_ms\":5.5,\"frames_decoded\":11534336,\"frames_trimmed\":1526736,"
        "\"frames_caught_up\":509856,\"frames_silence\":1542356,\"frames_skipped\":4800,"
        "\"frames_idle_skipped\":17675,\"sink_reopens\":1,\"playout_target_ms\":120,"
        "\"playout_depth_ms\":118.5,\"playout_depth_min_ms\":61,\"playout_depth_max_ms\":124,"
        "\"playout_offset_ms\":121,\"playout_reported_offset_ms\":119,\"playout_underruns\":1,"
        "\"playout_anchors\":2,\"playout_resumes\":1,\"frames_padded\":240,\"frames_shed\":96,"
        "\"credit_window\":4,"
        "\"max_unacked_held\":3,\"max_arrival_burst\":3,"
        "\"playout_shed_residual_chunks\":2,\"playout_shed_residual_peak_ms\":75}");
    // Lifetime: a reopened route's counters add to the earlier routes'.
    audio::RouterStats earlier{};
    earlier.frames_decoded = 100;
    earlier.frames_trimmed = 7;
    earlier.playout_underruns = 2;
    earlier.playout_shed_residual_chunks = 3;
    earlier.playout_shed_residual_peak = aa::core::Nanoseconds{80'000'000};
    earlier.max_path_latency = aa::core::Nanoseconds{9'000'000};
    earlier.playout_depth_min = aa::core::Nanoseconds{40'000'000};
    earlier.playout_target_max = audio::kMaxPlayoutDepth;
    timing.playout_target_min = audio::kWirelessPlayoutDepth;
    timing.playout_target = timing.playout_target_max = aa::core::Nanoseconds{150'000'000};
    const auto total = audio::accumulate_router_stats(earlier, timing);
    const auto adaptive = audio::media_timing_json(total, context);
    EXPECT_NE(adaptive.find("\"playout_target_ms\":150,"), std::string::npos);
    EXPECT_NE(adaptive.find("\"playout_target_min_ms\":120,\"playout_target_max_ms\":180"), std::string::npos);
    EXPECT_EQ(total.frames_decoded, 11'534'436U);
    EXPECT_EQ(total.frames_trimmed, 1'526'743U);
    EXPECT_EQ(total.playout_underruns, 3U);
    EXPECT_EQ(total.playout_shed_residual_chunks, 5U);
    EXPECT_EQ(total.playout_shed_residual_peak.count, 80'000'000);
    EXPECT_EQ(total.max_path_latency, aa::core::Nanoseconds{9'000'000});
    EXPECT_EQ(total.playout_depth_min, aa::core::Nanoseconds{40'000'000});
    EXPECT_EQ(total.playout_depth, timing.playout_depth);
    // A/V: a playout write reports its content (arrival-clock) times and the
    // offset; the arrival model's record is unchanged.
    audio::WriteCompletion played{aa::core::Nanoseconds{121'000}, aa::core::Nanoseconds{141'000},
                                  aa::core::Nanoseconds{20'500}, aa::core::Nanoseconds{122'000},
                                  audio::PlaybackSlotAbsence::none, aa::core::Nanoseconds{120'000},
                                  aa::core::Nanoseconds{120'000}};
    EXPECT_EQ(audio::audio_write_completed_json(played),
              "{\"event\":\"audio_write_completed\",\"scheduled_ns\":1000,"
              "\"scheduled_end_ns\":21000,\"playout_offset_ns\":120000,\"completed_ns\":20500,"
              "\"presented_ns\":122000,\"playback_slot_absence\":null}");
    // While an offset increase is absorbed the content interval is shorter.
    played.playout_end_offset = aa::core::Nanoseconds{130'000};
    EXPECT_NE(audio::audio_write_completed_json(played).find(
                  "\"scheduled_ns\":1000,\"scheduled_end_ns\":11000,\"playout_offset_ns\":120000,"),
              std::string::npos);
    EXPECT_EQ(
        audio::audio_catch_up_json(960, 1920, 48000, 3, 4800),
        "{\"event\":\"audio_catch_up\",\"frames\":960,\"frames_total\":1920,\"rate\":48000,"
        "\"events_lifetime\":3,\"frames_lifetime\":4800}");
}

TEST(WirelessAudioWorker, ReconnectResetsGenerationAndFailureSurfacesPollErrorJson) {
    auto gate = std::make_shared<SinkGate>();
    audio::AudioRenderWorker audio{
        wr::audio_config(audio::SinkBackend::pulse), wr::audio_telemetry(), fake_router(gate)};
    ASSERT_TRUE(audio.ready());

    wr::Media media{audio};

    // First wireless connection delivers an audio frame.
    {
        SessionHarness h1;
        ASSERT_NO_FATAL_FAILURE(h1.start(media));
        ASSERT_TRUE(h1.send_service(100, av_data_message(1'000'000'000ULL, wiredtest::pcm_unit())));
        ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
        ASSERT_TRUE(app::service_audio_completions(h1.session, audio));
    }

    // Reconnect: a second WiredSession binds the same Media / AudioRenderWorker.
    // begin_session() inside Media::bind() resets stale per-session generation/rejection state.
    SessionHarness h2;
    ASSERT_NO_FATAL_FAILURE(h2.start(media));
    const std::size_t ack_baseline = h2.transport.sent_count();
    ASSERT_TRUE(h2.send_service(100, av_data_message(2'000'000'000ULL, wiredtest::pcm_unit())));
    ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
    ASSERT_TRUE(app::service_audio_completions(h2.session, audio));
    EXPECT_EQ(h2.count_acks(ack_baseline, 100, -7), 1U);

    {
        std::lock_guard lock(gate->mutex);
        EXPECT_EQ(gate->writes_completed, 2U);
    }

    // Failure forensics parity: set active media_audio generation deterministically
    // and submit a negative timestamp to latch audio_sink_failure with full context.
    const auto role = proto::ChannelRole::media_audio;
    audio.invalidate(role, 99);
    ASSERT_TRUE(audio.submit({{role, 99, {-1LL}}, wiredtest::pcm_unit()}, {role, 99, 99, 2}));
    ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
    ASSERT_TRUE(audio.failure());
    EXPECT_EQ(audio.failure()->code(), aa::ErrorCode::invalid_argument);
    const auto failure_json = audio::audio_failure_event_json(
        "audio_sink_failure", audio.failure()->code(), audio.failure_context());
    EXPECT_NE(failure_json.find("\"event\":\"err\",\"detail\":\"audio_sink_failure\","),
              std::string::npos) << failure_json;
    EXPECT_NE(failure_json.find("\"audio_failure\":{"), std::string::npos) << failure_json;

    // Wireless post-stop poll_error_json overload formats ipc_queue_full cleanly without a live session.
    const auto poll_json = app::poll_error_json(aa::ErrorCode::ipc_queue_full, audio);
    EXPECT_NE(poll_json.find("\"event\":\"err\",\"detail\":\"poll\",\"code\":\"ipc_queue_full\""),
              std::string::npos) << poll_json;

    audio.stop();
    EXPECT_FALSE(audio.finish());
}

TEST(WirelessAudioWorker, SessionResetClearsPriorBypassAndProtectsNewPcmFromLateWriteError) {
    // 1. Existing stall bypass in epoch 1 must not drop or prematurely ACK epoch 2 PCM
    //    submitted after begin_session() with reused identity while write 1 is still blocked.
    {
        wr::running.store(true);
        auto gate = std::make_shared<SinkGate>();
        gate->block_write_index = 1;

        std::string output;
        bool ready_ok = false;
        bool idle_ok = false;
        bool finish_ok = false;
        {
            StdoutCapture capture;
            diag::StdoutLogScope logging{wr::running};
            audio::AudioRenderWorker audio{
                wireless_drift_rules_config(), wr::audio_telemetry(),
                fake_router(gate)};
            ready_ok = audio.ready().has_value();
            if (ready_ok) {
                wr::Media media{audio};
                SessionHarness h1;
                h1.start(media);
                const std::size_t h1_base = h1.transport.sent_count();
                EXPECT_TRUE(h1.send_service(100, av_data_message(2'000'000'000ULL, pcm_50ms())));
                EXPECT_TRUE(app::service_audio_completions(h1.session, audio));
                EXPECT_TRUE(gate->wait_entered(1));
                EXPECT_TRUE(h1.send_service(100, av_data_message(2'050'000'000ULL, pcm_50ms())));
                EXPECT_TRUE(app::service_audio_completions(h1.session, audio));
                EXPECT_TRUE(h1.send_service(100, av_data_message(2'100'000'000ULL, pcm_50ms())));
                EXPECT_TRUE(app::service_audio_completions(h1.session, audio));
                {
                    std::unique_lock lock(gate->mutex);
                    (void)gate->cv.wait_for(lock, std::chrono::milliseconds{275}, [] { return false; });
                }
                EXPECT_TRUE(app::service_audio_completions(h1.session, audio));
                EXPECT_EQ(h1.count_acks(h1_base, 100, -7), 3U);

                // Epoch 2 starts with the same AV session ID (-7) and earlier timestamp while
                // epoch 1's blocked sink write is still held inside GatedAudioSink::write().
                SessionHarness h2;
                h2.start(media);
                const std::size_t h2_base = h2.transport.sent_count();
                EXPECT_TRUE(h2.send_service(100, av_data_message(1'000'000'000ULL, pcm_50ms())));
                EXPECT_TRUE(app::service_audio_completions(h2.session, audio));
                EXPECT_EQ(h2.count_acks(h2_base, 100, -7), 1U);

                gate->release();
                idle_ok = audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2});
                EXPECT_TRUE(app::service_audio_completions(h2.session, audio));
                EXPECT_FALSE(audio.failure().has_value());
            }
            audio.stop();
            finish_ok = audio.finish().has_value();
            logging.log.finish();
            output = capture.stop();
        }
        EXPECT_TRUE(ready_ok);
        EXPECT_TRUE(idle_ok);
        EXPECT_TRUE(finish_ok);
        std::lock_guard lock(gate->mutex);
        EXPECT_EQ(gate->writes_entered, 2U) << output;
        EXPECT_EQ(gate->writes_completed, 2U) << output;
    }

    // 2. Without a preexisting bypass, a late sink_write_error from retired epoch 1 must
    //    still reopen the sink without calling enter_bypass_locked() on epoch 2's queue.
    {
        wr::running.store(true);
        auto gate = std::make_shared<SinkGate>();
        gate->block_write_index = 1;
        gate->fail_first_write = true;

        std::string output;
        bool ready_ok = false;
        bool idle_ok = false;
        bool finish_ok = false;
        std::size_t acks_before_release = 0;
        std::size_t acks_after_reopen = 0;
        {
            StdoutCapture capture;
            diag::StdoutLogScope logging{wr::running};
            audio::AudioRenderWorker audio{
                wireless_drift_rules_config(), wr::audio_telemetry(),
                fake_router(gate)};
            ready_ok = audio.ready().has_value();
            if (ready_ok) {
                wr::Media media{audio};
                SessionHarness h1;
                h1.start(media);
                EXPECT_TRUE(h1.send_service(100, av_data_message(2'000'000'000ULL, pcm_50ms())));
                EXPECT_TRUE(app::service_audio_completions(h1.session, audio));
                EXPECT_TRUE(gate->wait_entered(1));

                // Epoch 2 queues 3 chunks (chunk 3 deferred) before retired write 1 fails.
                SessionHarness h2;
                h2.start(media);
                const std::size_t h2_base = h2.transport.sent_count();
                EXPECT_TRUE(h2.send_service(100, av_data_message(1'000'000'000ULL, pcm_50ms())));
                EXPECT_TRUE(app::service_audio_completions(h2.session, audio));
                EXPECT_TRUE(h2.send_service(100, av_data_message(1'050'000'000ULL, pcm_50ms())));
                EXPECT_TRUE(app::service_audio_completions(h2.session, audio));
                EXPECT_TRUE(h2.send_service(100, av_data_message(1'100'000'000ULL, pcm_50ms())));
                EXPECT_TRUE(app::service_audio_completions(h2.session, audio));
                acks_before_release = h2.count_acks(h2_base, 100, -7);

                gate->release();
                idle_ok = audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2});
                EXPECT_TRUE(app::service_audio_completions(h2.session, audio));
                acks_after_reopen = h2.count_acks(h2_base, 100, -7);
                EXPECT_FALSE(audio.failure().has_value());
            }
            audio.stop();
            finish_ok = audio.finish().has_value();
            logging.log.finish();
            output = capture.stop();
        }
        EXPECT_TRUE(ready_ok);
        EXPECT_EQ(acks_before_release, 2U);
        EXPECT_TRUE(idle_ok);
        EXPECT_EQ(acks_after_reopen, 3U);
        EXPECT_TRUE(finish_ok);
        EXPECT_EQ(output.find("\"trigger\":\"sink_write_error\""), std::string::npos) << output;
        std::lock_guard lock(gate->mutex);
        EXPECT_GE(gate->sinks_opened, 2U);
        EXPECT_EQ(gate->writes_entered, 4U) << output;
        EXPECT_EQ(gate->writes_completed, 3U) << output;
    }
}

// #155 F2/F4: normal wireless TCP coalesced delivery (3 x 50 ms chunks within
// 5 ms) must not be trimmed under the production wireless default (catch-up off),
// while configuring the 90 ms watermark trims a post-stall burst and survives.
TEST(WirelessAudioWorker, NormalCoalescedBurstIsNotTrimmedAndPostStallBurstCatchesUpWhenEnabled) {
    // 1. Production wireless default (catch-up off): 3 x 50 ms chunks arriving
    //    within 2 ms produce zero catch-up loss and deliver all three writes.
    {
        wr::running.store(true);
        auto gate = std::make_shared<SinkGate>();
        std::string output;
        std::optional<audio::RouterReport> report;
        bool finish_ok = false;
        {
            StdoutCapture capture;
            diag::StdoutLogScope logging{wr::running};
            audio::AudioRenderWorker audio{
                wr::audio_config(audio::SinkBackend::pulse), wr::audio_telemetry(),
                fake_router(gate)};
            ASSERT_TRUE(audio.ready());
            wr::Media media{audio};
            SessionHarness h;
            ASSERT_NO_FATAL_FAILURE(h.start(media));
            for (std::uint64_t i = 0; i < 3; ++i) {
                ASSERT_TRUE(h.send_service(100, av_data_message(1'000'000'000ULL + i * 50'000'000ULL,
                                                                pcm_50ms())));
                ASSERT_TRUE(app::service_audio_completions(h.session, audio));
                h.clock.advance(aa::core::Milliseconds{1});
            }
            ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
            ASSERT_TRUE(app::service_audio_completions(h.session, audio));
            EXPECT_FALSE(audio.failure().has_value());
            audio.stop();
            finish_ok = audio.finish().has_value();
            report = audio.final_report();
            logging.log.finish();
            output = capture.stop();
        }
        EXPECT_TRUE(finish_ok) << output;
        ASSERT_TRUE(report.has_value());
        EXPECT_EQ(report->stats.frames_caught_up, 0U) << output;
        EXPECT_EQ(output.find("\"event\":\"audio_catch_up\""), std::string::npos) << output;
        std::lock_guard lock(gate->mutex);
        EXPECT_EQ(gate->writes_completed, 3U);
    }

    // 2. Wireless with catch-up configured on (90 ms): a 16-chunk post-stall
    //    burst stamped at one arrival is trimmed instead of ending the session.
    {
        wr::running.store(true);
        auto gate = std::make_shared<SinkGate>();
        std::string output;
        std::optional<audio::RouterReport> report;
        bool finish_ok = false;
        aa::core::Nanoseconds arrival{};
        {
            StdoutCapture capture;
            diag::StdoutLogScope logging{wr::running};
            audio::AudioRenderWorker audio{
                wr::audio_config(audio::SinkBackend::pulse, aa::core::Nanoseconds{90'000'000},
                                 aa::core::Nanoseconds{0}),
                wr::audio_telemetry(), fake_router(gate)};
            ASSERT_TRUE(audio.ready());
            wr::Media media{audio};
            SessionHarness h;
            ASSERT_NO_FATAL_FAILURE(h.start(media));
            arrival = h.clock.now();
            const std::vector<std::byte> chunk_42ms(8192, std::byte{0x22});
            for (std::uint64_t i = 0; i < 16; ++i) {
                ASSERT_TRUE(h.send_service(100, av_data_message(1'000'000'000ULL + i * 42'666'667ULL,
                                                                chunk_42ms)));
                ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
                ASSERT_TRUE(app::service_audio_completions(h.session, audio));
                ASSERT_FALSE(audio.failure().has_value()) << i;
            }
            h.clock.advance(aa::core::Milliseconds{100});
            ASSERT_TRUE(h.send_service(100, av_data_message(2'000'000'000ULL, chunk_42ms)));
            ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
            ASSERT_TRUE(app::service_audio_completions(h.session, audio));
            EXPECT_FALSE(audio.failure().has_value());
            audio.stop();
            finish_ok = audio.finish().has_value();
            report = audio.final_report();
            logging.log.finish();
            output = capture.stop();
        }
        EXPECT_TRUE(finish_ok) << output;
        EXPECT_EQ(output.find("\"event\":\"err\""), std::string::npos) << output;
        ASSERT_TRUE(report.has_value());
        EXPECT_FALSE(report->render_failure.has_value());
        EXPECT_GT(report->stats.frames_caught_up, 0U);
        const std::regex catch_up{
            R"(\{"event":"audio_catch_up","frames":([0-9]+),"frames_total":([0-9]+),"rate":48000,"events_lifetime":([0-9]+),"frames_lifetime":([0-9]+),"emit_ns":[0-9]+\})"};
        std::uint64_t logged = 0;
        std::uint64_t last_total = 0;
        std::size_t events = 0;
        for (auto it = std::sregex_iterator(output.begin(), output.end(), catch_up);
             it != std::sregex_iterator{}; ++it) {
            logged += std::stoull((*it)[1].str());
            last_total = std::stoull((*it)[2].str());
            ++events;
            EXPECT_EQ(std::stoull((*it)[3].str()), events) << output;
            EXPECT_EQ(std::stoull((*it)[4].str()), logged) << output;
        }
        EXPECT_GT(events, 0U) << output;
        EXPECT_EQ(logged, report->stats.frames_caught_up) << output;
        EXPECT_EQ(last_total, report->stats.frames_caught_up) << output;
        std::lock_guard lock(gate->mutex);
        ASSERT_FALSE(gate->timestamps.empty());
        EXPECT_LE(gate->timestamps.back().count, arrival.count + 100'000'000 + 90'000'000);
    }
}

// #155 F4: worker-lifetime catch-up totals (events_lifetime, frames_lifetime)
// continue monotonically across a real sink_write_error + sink reopen while
// per-router frames_total resets on the reopened AudioRouter.
TEST(WirelessAudioWorker, CatchUpLifetimeTotalsSurviveRealSinkReopen) {
    wr::running.store(true);
    auto gate = std::make_shared<SinkGate>();
    std::string output;
    std::optional<audio::RouterReport> report;
    bool finish_ok = false;
    {
        StdoutCapture capture;
        diag::StdoutLogScope logging{wr::running};
        audio::AudioRenderWorker audio{
            wr::audio_config(audio::SinkBackend::pulse, aa::core::Nanoseconds{90'000'000},
                                 aa::core::Nanoseconds{0}),
            wr::audio_telemetry(), fake_router(gate)};
        ASSERT_TRUE(audio.ready());
        const auto role = proto::ChannelRole::media_audio;
        const std::vector<std::byte> chunk(8192, std::byte{0x33}); // 2048 frames (42.67 ms)
        const auto base = audio::AudioRenderWorker::monotonic_now().count;
        std::uint64_t seq = 1;

        // Burst 1: 6 chunks at base -> chunks 4-6 caught up (3 events, 3 * 1808 = 5424 frames).
        for (int i = 0; i < 6; ++i, ++seq) {
            ASSERT_TRUE(audio.submit({{role, seq, {base}}, chunk}, {role, 0, seq, 7}));
            ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
            ASSERT_FALSE(audio.failure().has_value()) << seq;
        }

        // Force a real sink_write_error on the next write -> worker reopens a fresh sink.
        {
            std::lock_guard lock(gate->mutex);
            gate->fail_write_index = gate->writes_entered + 1;
        }
        ASSERT_TRUE(audio.submit({{role, seq, {base + 100'000'000}}, chunk}, {role, 0, seq, 7}));
        ++seq;
        ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
        ASSERT_FALSE(audio.failure().has_value());
        {
            std::lock_guard lock(gate->mutex);
            ASSERT_GE(gate->sinks_opened, 2U);
            gate->fail_write_index = 0;
        }

        // Burst 2 on the reopened router: 6 chunks at base + 300 ms -> 3 more events (5424 frames).
        for (int i = 0; i < 6; ++i, ++seq) {
            ASSERT_TRUE(audio.submit({{role, seq, {base + 300'000'000}}, chunk}, {role, 0, seq, 7}));
            ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
            ASSERT_FALSE(audio.failure().has_value()) << seq;
        }

        audio.stop();
        finish_ok = audio.finish().has_value();
        report = audio.final_report();
        logging.log.finish();
        output = capture.stop();
    }

    EXPECT_TRUE(finish_ok) << output;
    EXPECT_EQ(output.find("\"event\":\"err\""), std::string::npos) << output;
    EXPECT_NE(output.find("\"event\":\"audio_sink_selected\",\"origin\":\"reopen\""),
              std::string::npos) << output;
    ASSERT_TRUE(report.has_value());
    EXPECT_EQ(report->stats.frames_caught_up, 3U * 1808U);

    struct Record {
        std::uint64_t frames;
        std::uint64_t frames_total;
        std::uint64_t events_lifetime;
        std::uint64_t frames_lifetime;
    };
    const std::regex catch_up{
        R"(\{"event":"audio_catch_up","frames":([0-9]+),"frames_total":([0-9]+),"rate":48000,"events_lifetime":([0-9]+),"frames_lifetime":([0-9]+),"emit_ns":[0-9]+\})"};
    std::vector<Record> records;
    for (auto it = std::sregex_iterator(output.begin(), output.end(), catch_up);
         it != std::sregex_iterator{}; ++it) {
        records.push_back({std::stoull((*it)[1].str()), std::stoull((*it)[2].str()),
                           std::stoull((*it)[3].str()), std::stoull((*it)[4].str())});
    }
    ASSERT_EQ(records.size(), 6U) << output;
    // Before reopen: frames_total tracks frames_lifetime (1808, 3616, 5424).
    for (std::size_t i = 0; i < 3; ++i) {
        EXPECT_EQ(records[i].frames, 1808U);
        EXPECT_EQ(records[i].frames_total, (i + 1) * 1808U);
        EXPECT_EQ(records[i].events_lifetime, i + 1);
        EXPECT_EQ(records[i].frames_lifetime, (i + 1) * 1808U);
    }
    // After reopen: frames_total resets (1808, 3616, 5424) while lifetime totals keep advancing.
    for (std::size_t i = 3; i < 6; ++i) {
        EXPECT_EQ(records[i].frames, 1808U);
        EXPECT_EQ(records[i].frames_total, (i - 2) * 1808U);
        EXPECT_LT(records[i].frames_total, records[i].frames_lifetime);
        EXPECT_EQ(records[i].events_lifetime, i + 1);
        EXPECT_EQ(records[i].frames_lifetime, (i + 1) * 1808U);
    }
}

// The run record's counts when no new sink opens: the failed route counts once.
TEST(WirelessAudioWorker, FailedReopenCountsItsRouteOnce) {
    auto gate = std::make_shared<SinkGate>();
    gate->fail_write_index = 1;
    std::atomic<unsigned> opens{0};
    audio::AudioRenderWorker audio{
        wireless_drift_rules_config(), {},
        [&](const audio::RouterConfig& config) -> aa::core::Result<audio::AudioRouter> {
            if (++opens > 1) return aa::Error{aa::ErrorCode::audio_sink_unavailable};
            return fake_router(gate)(config);
        }};
    ASSERT_TRUE(audio.ready());
    const auto role = proto::ChannelRole::media_audio;
    ASSERT_TRUE(audio.submit({{role, 1, audio::AudioRenderWorker::monotonic_now()}, pcm_50ms()}, {role, 0, 1, 7}));
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds{3};
    while (!audio.failure() && std::chrono::steady_clock::now() < until) {
        std::this_thread::sleep_for(std::chrono::milliseconds{2});
    }
    ASSERT_TRUE(audio.failure());
    (void)audio.finish();
    const auto account = audio.final_account();
    ASSERT_TRUE(account);
    EXPECT_EQ(account->stats.frames_decoded, 2400U);
    EXPECT_EQ(account->stats.frames_discarded, 2400U);
    EXPECT_FALSE(account->tail_known);
}

// A packet the router refuses never plays, nor do those that waited for it.
TEST(WirelessAudioWorker, RefusedPacketsCountAsUndecoded) {
    auto gate = std::make_shared<SinkGate>();
    audio::AudioRenderWorker audio{
        wr::audio_config(audio::SinkBackend::pulse, {}, audio::kWirelessPlayoutDepth), {}, fake_router(gate)};
    ASSERT_TRUE(audio.ready());
    const auto role = proto::ChannelRole::system_audio;
    const std::vector<std::byte> too_short(2, std::byte{0x11}); // waits for more input
    const std::vector<std::byte> broken(641, std::byte{0x11});  // ends inside a sample
    const auto at = audio::AudioRenderWorker::monotonic_now();
    ASSERT_TRUE(audio.submit({{role, 1, at}, too_short}, {role, 0, 1, 7}));
    ASSERT_TRUE(audio.submit({{role, 2, at}, broken}, {role, 0, 2, 7}));
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds{3};
    while (!audio.failure() && std::chrono::steady_clock::now() < until) {
        std::this_thread::sleep_for(std::chrono::milliseconds{2});
    }
    ASSERT_TRUE(audio.failure());
    (void)audio.finish();
    const auto account = audio.final_account();
    ASSERT_TRUE(account);
    EXPECT_EQ(account->stats.frames_decoded, 0U);
    EXPECT_EQ(account->stats.chunks_undecoded, 2U);
}

// The same when a render step took the short packet off the queue first: its input
// still waits in the router, whether a later packet is refused or the stream is dropped.
TEST(WirelessAudioWorker, HeldPacketTakenByARenderStepCountsAsUndecoded) {
    const auto role = proto::ChannelRole::system_audio;
    const std::vector<std::byte> too_short(2, std::byte{0x11});
    const std::vector<std::byte> broken(641, std::byte{0x11});
    for (const bool refused : {true, false}) {
        auto opened = fake_router(std::make_shared<SinkGate>())(
            wr::audio_config(audio::SinkBackend::pulse, {}, audio::kWirelessPlayoutDepth));
        ASSERT_TRUE(opened);
        auto router = std::move(opened).value();
        const auto at = audio::AudioRenderWorker::monotonic_now();
        ASSERT_TRUE(router.submit({{role, 1, at}, too_short}, at));
        const auto step = router.render_step();
        ASSERT_TRUE(step);
        ASSERT_EQ(step.value().completed.size(), 1U);
        if (refused) {
            // The refused packet itself is the caller's to count.
            EXPECT_FALSE(router.submit({{role, 2, at}, broken}, at));
        } else {
            router.cancel_pending(role);
        }
        EXPECT_EQ(router.report().stats.chunks_undecoded, 1U) << "refused " << refused;
    }
}

// #520: replacing a failed sink is slow. The session thread's submit() does not
// wait for it, the ACK is held until it is done, and the new sink plays the audio.
TEST(WirelessAudioWorker, SlowSinkReopenDoesNotBlockSubmit) {
    auto gate = std::make_shared<SinkGate>();
    gate->fail_write_index = 1;
    std::promise<void> release;
    std::atomic<unsigned> opens{0};
    audio::AudioRenderWorker audio{
        wr::audio_config(audio::SinkBackend::pulse, {}, audio::kWirelessPlayoutDepth), {},
        [&, released = release.get_future().share()](const audio::RouterConfig& config) {
            if (++opens > 1) (void)released.wait_for(std::chrono::seconds{3});
            return fake_router(gate)(config);
        },
        audio::AudioRenderWorker::monotonic_now,
        audio::AudioRenderWorker::kDefaultAckReleaseDrainTimeout, audio::AudioCreditPolicy{4}};
    ASSERT_TRUE(audio.ready());
    const auto role = proto::ChannelRole::media_audio;
    const std::vector<std::byte> chunk(8192, std::byte{0x33});
    const auto submit = [&](std::uint64_t seq) {
        return audio.submit({{role, seq, audio::AudioRenderWorker::monotonic_now()}, chunk}, {role, 0, seq, 7});
    };
    const auto take = [&](std::chrono::milliseconds wait) {
        return audio.take_completion(std::chrono::steady_clock::now() + wait);
    };
    ASSERT_TRUE(submit(1));
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds{3};
    while (!audio.reopening() && std::chrono::steady_clock::now() < until) {
        std::this_thread::sleep_for(std::chrono::milliseconds{2});
    }
    ASSERT_TRUE(audio.reopening());
    const auto began = std::chrono::steady_clock::now();
    // The phone's whole window arrives meanwhile.
    for (std::uint64_t seq = 2; seq <= 5; ++seq) { ASSERT_TRUE(submit(seq)) << seq; }
    EXPECT_LT(std::chrono::steady_clock::now() - began, std::chrono::seconds{1});
    EXPECT_FALSE(take(std::chrono::milliseconds{50}));
    release.set_value();
    for (std::uint64_t seq = 1; seq <= 5; ++seq) {
        const auto completion = take(std::chrono::seconds{3});
        ASSERT_TRUE(completion) << seq;
        EXPECT_EQ(completion->sequence, seq);
    }
    ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{3}));
    EXPECT_FALSE(audio.failure());
    EXPECT_TRUE(audio.finish());
    std::size_t played = 0;
    for (std::size_t write = 1; write < gate->pcm.size(); ++write) { // write 0 failed
        played += static_cast<std::size_t>(std::count(gate->pcm[write].begin(), gate->pcm[write].end(), std::byte{0x33}));
    }
    EXPECT_EQ(played, 4 * chunk.size());
}

// #520: replacing a failed sink hangs. An owner that submits or only polls
// sees the worker fail at the limit.
TEST(WirelessAudioWorker, HungSinkReopenFailsTheWorkerInBoundedTime) {
    for (const bool by_submit : {true, false}) {
        SCOPED_TRACE(by_submit);
        auto gate = std::make_shared<SinkGate>();
        gate->fail_write_index = 1;
        std::promise<void> release;
        std::atomic<unsigned> opens{0};
        audio::AudioRenderWorker audio{
            wr::audio_config(audio::SinkBackend::pulse), {},
            [&, released = release.get_future().share()](const audio::RouterConfig& config) {
                // Bounded only so that a regression fails instead of hanging.
                if (++opens > 1) (void)released.wait_for(std::chrono::seconds{5});
                return fake_router(gate)(config);
            },
            audio::AudioRenderWorker::monotonic_now,
            audio::AudioRenderWorker::kDefaultAckReleaseDrainTimeout, {}, std::chrono::milliseconds{200}};
        ASSERT_TRUE(audio.ready());
        const auto role = proto::ChannelRole::media_audio;
        const std::vector<std::byte> chunk(8192, std::byte{0x33});
        const auto submit = [&](std::uint64_t seq) {
            return audio.submit({{role, seq, audio::AudioRenderWorker::monotonic_now()}, chunk}, {role, 0, seq, 7});
        };
        ASSERT_TRUE(submit(1));
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds{3};
        while (opens.load() < 2 && std::chrono::steady_clock::now() < until) {
            std::this_thread::sleep_for(std::chrono::milliseconds{2});
        }
        ASSERT_EQ(opens.load(), 2U);
        const auto began = std::chrono::steady_clock::now();
        if (by_submit) {
            ASSERT_TRUE(submit(2));
            std::this_thread::sleep_for(std::chrono::milliseconds{250});
            const auto refused = submit(3);
            ASSERT_FALSE(refused);
            EXPECT_EQ(refused.error().code(), aa::ErrorCode::timeout);
        } else {
            while (!audio.failure() && std::chrono::steady_clock::now() < began + std::chrono::seconds{3}) {
                audio.expire_reopen();
                std::this_thread::sleep_for(std::chrono::milliseconds{2});
            }
        }
        EXPECT_LT(std::chrono::steady_clock::now() - began, std::chrono::seconds{2});
        ASSERT_TRUE(audio.failure());
        EXPECT_EQ(audio.failure()->code(), aa::ErrorCode::timeout);
        EXPECT_FALSE(audio.wait_exited_for(std::chrono::milliseconds{50}));
        // The open returns after all: the worker ends without playing on it.
        release.set_value();
        EXPECT_TRUE(audio.wait_exited_for(std::chrono::seconds{3}));
        EXPECT_FALSE(audio.finish());
    }
}

// ---- Credit window + playout (owner decision 2026-11-20) --------------------

// One 2048-frame A26 media chunk (42.67 ms of 48 kHz stereo PCM).
std::vector<std::byte> pcm_chunk_2048() { return std::vector<std::byte>(8192, std::byte{0x20}); }

constexpr std::int64_t kChunkNs = 2048LL * 1'000'000'000LL / 48000LL;

struct CollectedTelemetry final {
    std::mutex mutex;
    std::vector<std::string> lines;
    std::vector<std::string> kinds;

    audio::AudioTelemetryCallbacks callbacks() {
        const auto line = [this](const std::string& value) {
            std::lock_guard lock(mutex);
            lines.push_back(value);
            kinds.emplace_back("line");
        };
        return {line,
                [this](std::string_view kind, const std::string& value) {
                    std::lock_guard lock(mutex);
                    lines.push_back(value);
                    kinds.emplace_back(kind);
                },
                line};
    }

    [[nodiscard]] std::vector<std::string> of(std::string_view kind) {
        std::lock_guard lock(mutex);
        std::vector<std::string> out;
        for (std::size_t i = 0; i < kinds.size(); ++i) {
            if (kinds[i] == kind) { out.push_back(lines[i]); }
        }
        return out;
    }
};

// The production wireless policy (wr::audio_config(): playout, 120 ms) and
// credit window, with write completions kept in the test instead of stdout.
[[nodiscard]] audio::RouterConfig quiet_wireless_config() {
    auto config = wr::audio_config(audio::SinkBackend::pulse);
    config.on_write_completed = {};
    return config;
}

// The same with the #182 drift rules (see wireless_drift_rules_config()): the
// history tests below exercise cancel-on-stop, which a lossless stop replaces
// by playing out what was accepted.
[[nodiscard]] audio::RouterConfig quiet_drift_rules_config() {
    auto config = quiet_wireless_config();
    config.playout.lossless = false;
    return config;
}

TEST(WirelessAudioWorker, CreditWindowAdvertisesFourAndKeepsFourChunksInFlight) {
    auto gate = std::make_shared<SinkGate>();
    gate->block_write_index = 1;
    CollectedTelemetry telemetry;
    audio::AudioRenderWorker audio{quiet_wireless_config(), telemetry.callbacks(), fake_router(gate),
                                   audio::AudioRenderWorker::monotonic_now,
                                   audio::AudioRenderWorker::kDefaultAckReleaseDrainTimeout,
                                   audio::AudioCreditPolicy{audio::kWirelessCreditWindow}};
    ASSERT_TRUE(audio.ready());
    EXPECT_EQ(audio.credit_window(), 4U);
    wr::Media media{audio};
    SessionHarness h;
    ASSERT_NO_FATAL_FAILURE(h.start(media));
    // The media channel's ready advertised max_unacked 4 (the A26 logs it as
    // "maxUnackedFramesAllowed").
    const std::array<std::uint32_t, 1> indices{0};
    EXPECT_EQ(h.count_payload(0, 100, proto::encode_av_sink_ready(indices, 4).value()), 1U);
    EXPECT_EQ(h.count_payload(0, 100, proto::encode_av_sink_ready().value()), 0U);
    const std::size_t ack_baseline = h.transport.sent_count();

    // The phone sends four chunks without waiting; the first write blocks.
    for (int i = 0; i < 4; ++i) {
        h.clock.set(aa::core::Nanoseconds{1'000'000'000LL + i * kChunkNs});
        ASSERT_TRUE(h.send_service(100, av_data_message(static_cast<std::uint64_t>(i), pcm_chunk_2048())));
    }
    ASSERT_TRUE(gate->wait_entered(1));
    EXPECT_EQ(audio.max_unacked_held(), 4U);
    // All four fit the scaled reservation: each is acked while write 1 is held.
    ASSERT_TRUE(app::service_audio_completions(h.session, audio));
    EXPECT_EQ(h.count_acks(ack_baseline, 100, -7), 4U);
    gate->release();
    ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
    audio.stop();
    EXPECT_TRUE(audio.finish());
    ASSERT_TRUE(audio.final_report());
    EXPECT_EQ(audio.final_report()->stats.frames_retained, 4U * 2048U);
    EXPECT_EQ(audio.final_report()->stats.frames_trimmed, 0U);
}

TEST(WirelessAudioWorker, DiagnosticTimingLogsIngressAndAcksOnlyWhenEnabled) {
    for (const bool enabled : {false, true}) {
        SCOPED_TRACE(enabled);
        StdoutCapture capture;
        const auto before = aa::channels::av_observation_now();
        {
            diag::StdoutLogScope logging{wr::running};
            auto gate = std::make_shared<SinkGate>();
            audio::AudioRenderWorker audio{quiet_wireless_config(), wr::audio_telemetry(enabled),
                                           fake_router(gate), [] { return aa::core::Nanoseconds{123456}; }};
            ASSERT_TRUE(audio.ready());
            wr::Media media{audio, 4U, enabled};
            media.video.set_idr_recovery({{}, {}, [] {
                return std::chrono::steady_clock::time_point{std::chrono::nanoseconds{234567}};
            }});
            auto config = media.config().session;
            config.session = aa::core::SessionId{42};
            SessionHarness h{config};
            ASSERT_NO_FATAL_FAILURE(h.start(media));
            h.clock.set(aa::core::Nanoseconds{345678});
            const auto ack_baseline = h.transport.sent_count();
            ASSERT_TRUE(h.send_service(100, av_data_message(987654, pcm_50ms())));
            ASSERT_TRUE(h.send_service(99, av_data_message(876543, wiredtest::kVideoIdr)));
            // Admission grants credit while the chunk is still buffering.
            ASSERT_TRUE(app::service_audio_completions(h.session, audio));
            EXPECT_EQ(h.count_acks(ack_baseline, 100, -7), 1U);
            EXPECT_EQ(h.count_acks(ack_baseline, 99, 1), 1U);
            audio.stop();
            EXPECT_TRUE(audio.finish());
        }
        const auto after = aa::channels::av_observation_now();
        const std::string output = capture.stop();
        const auto records = [&](std::string_view event) {
            auto lines = split_lines(output);
            const auto prefix = "{\"event\":\"" + std::string(event) + "\",";
            std::erase_if(lines, [&](const auto& line) { return !line.starts_with(prefix); });
            return lines;
        };
        const auto audio_ingress = records("audio_ingress");
        const auto video_ingress = records("video_ingress");
        const auto acks = records("av_ack");
        ASSERT_EQ(video_ingress.size(), 1U);
        const auto& video_line = video_ingress.front();
        EXPECT_NE(video_line.find("\"frame\":1,\"observed_ns\":234567"), std::string::npos);
        if (!enabled) {
            EXPECT_TRUE(audio_ingress.empty());
            EXPECT_TRUE(acks.empty());
            EXPECT_EQ(video_line.find("\"peer_timestamp_us\""), std::string::npos);
            EXPECT_EQ(video_line.find("\"message_sequence\""), std::string::npos);
            continue;
        }
        ASSERT_EQ(audio_ingress.size(), 1U);
        const std::regex audio_fields{
            R"("role":1,"message_sequence":([0-9]+),"peer_timestamp_us":987654,"receiver_input_at_ns":123456,"dispatch_ns":345678,"link_session":42,)"};
        std::smatch audio_match;
        ASSERT_TRUE(std::regex_search(audio_ingress.front(), audio_match, audio_fields));
        const std::regex video_fields{R"("peer_timestamp_us":876543,"message_sequence":([0-9]+),"dispatch_ns":345678,"link_session":42,)"};
        std::smatch video_match;
        ASSERT_TRUE(std::regex_search(video_line, video_match, video_fields));
        ASSERT_EQ(acks.size(), 2U);
        const std::regex ack_fields{
            R"("role":([01]),"message_sequence":([0-9]+),"ack_for":0,"sent_at_ns":([0-9]+),"error_code":null,"link_session":42,)"};
        for (std::size_t i = 0; i < acks.size(); ++i) {
            std::smatch ack_match;
            ASSERT_TRUE(std::regex_search(acks[i], ack_match, ack_fields)) << acks[i];
            EXPECT_EQ(ack_match[1].str(), std::to_string(i));
            EXPECT_EQ(ack_match[2].str(), i == 0 ? video_match[1].str() : audio_match[1].str());
            const auto sent_at = std::stoll(ack_match[3].str());
            EXPECT_LE(before, sent_at);
            EXPECT_LE(sent_at, after);
        }
    }
}

// The same worker with stop-and-wait keeps the old reservation exactly.
TEST(WirelessAudioWorker, StopAndWaitCreditPolicyAdvertisesOne) {
    auto gate = std::make_shared<SinkGate>();
    audio::AudioRenderWorker audio{quiet_wireless_config(), {}, fake_router(gate)};
    ASSERT_TRUE(audio.ready());
    EXPECT_EQ(audio.credit_window(), 1U);
    wr::Media media{audio};
    SessionHarness h;
    ASSERT_NO_FATAL_FAILURE(h.start(media));
    EXPECT_EQ(h.count_payload(0, 100, proto::encode_av_sink_ready().value()), 1U);
    audio.stop();
    EXPECT_TRUE(audio.finish());
}

TEST(WirelessAudioWorker, VideoCreditWindowDefaultsToFourAndHonorsOverride) {
    const std::array<std::uint32_t, 2> video_indices{0, 1};
    for (const std::uint32_t expected : {4U, 1U}) {
        auto gate = std::make_shared<SinkGate>();
        audio::AudioRenderWorker audio{quiet_wireless_config(), {}, fake_router(gate)};
        ASSERT_TRUE(audio.ready());
        wr::Media media = expected == 4U ? wr::Media{audio} : wr::Media{audio, expected};
        SessionHarness h;
        ASSERT_NO_FATAL_FAILURE(h.start(media));
        EXPECT_EQ(h.count_payload(0, 99, proto::encode_av_sink_ready(video_indices, expected).value()),
                  1U);
        EXPECT_EQ(h.count_payload(0, 99,
                                  proto::encode_av_sink_ready(video_indices, expected == 4U ? 1U : 4U).value()),
                  0U);
        audio.stop();
        EXPECT_TRUE(audio.finish());
    }
}

// #330: read the video READY the phone really gets, then use its credit: four
// pictures back to back, each delivered to the display and ACKed exactly once,
// in order, for the started session.
TEST(WirelessAudioWorker, VideoPicturesUseTheAdvertisedCreditWindow) {
    auto gate = std::make_shared<SinkGate>();
    audio::AudioRenderWorker audio{quiet_wireless_config(), {}, fake_router(gate)};
    ASSERT_TRUE(audio.ready());
    wr::Media media{audio};
    auto video_pair = videotest::make_pair(ipc::NegotiatedLimits{});
    ASSERT_TRUE(video_pair);
    media.video.install(std::move(video_pair.value().producer));
    SessionHarness h;
    ASSERT_NO_FATAL_FAILURE(h.start(media));

    std::vector<std::uint64_t> windows;
    for (const auto& payload : h.payloads(0, 99)) {
        if (const auto window = wiredtest::ready_max_unacked(payload)) { windows.push_back(*window); }
    }
    ASSERT_EQ(windows, std::vector<std::uint64_t>{4U});

    // Each picture has its own bytes (IDR, then P pictures with distinct slice
    // data), so a swapped, duplicated or lost picture changes what arrives.
    const auto picture = [](std::uint64_t i) {
        if (i == 0) { return wiredtest::kVideoIdr; }
        return std::vector<std::byte>{std::byte{0x00}, std::byte{0x00}, std::byte{0x00}, std::byte{0x01},
                                      std::byte{0x41}, static_cast<std::byte>(0x90U + i)};
    };
    for (std::uint64_t i = 0; i < windows.front(); ++i) {
        // Each picture earns exactly one ACK for the started session, at once.
        const auto before = h.transport.sent_count();
        ASSERT_TRUE(h.send_service(99, av_data_message(1'000'000'000ULL + i * 16'666'000ULL, picture(i))));
        EXPECT_EQ(h.payloads(before, 99),
                  std::vector<std::vector<std::byte>>{proto::encode_av_sink_ack(1).value()}) << i;
    }
    for (std::uint64_t i = 0; i < windows.front(); ++i) {
        const auto received = video_pair.value().consumer.receive(aa::core::Milliseconds{1000});
        ASSERT_TRUE(received) << i;
        ASSERT_EQ(received.value(), ipc::ReceiveStatus::complete) << i;
        const auto& unit = video_pair.value().consumer.access_unit().payload;
        std::vector<std::byte> bytes(unit.size());
        std::transform(unit.begin(), unit.end(), bytes.begin(), [](auto b) { return std::byte{b}; });
        EXPECT_EQ(bytes, picture(i)) << i;
    }
    audio.stop();
    EXPECT_TRUE(audio.finish());
}

struct WorkerReplay final {
    audio::RouterStats stats{};
    std::optional<aa::ErrorCode> failure{};
    std::uint64_t chunks{};
    std::vector<std::string> media_timing{};
    std::vector<std::string> underruns{};
    std::vector<std::string> anchors{};
    std::uint64_t max_unacked_held{};
    std::int64_t playout_offset{};
    std::uint64_t capped_holds{};
    // Every write's report, and (content time, hold the video source gave)
    // for a frame arriving with each chunk.
    std::vector<audio::WriteCompletion> completions{};
    std::vector<std::pair<std::int64_t, std::chrono::nanoseconds>> holds{};
    // Inside recorded gaps of the last 8 s: (lookup, the line between the
    // neighbouring writes' offsets, that line's slope x 1000).
    struct GapSample final {
        std::int64_t lookup;
        std::int64_t expected;
        std::int64_t slope_milli;
    };
    std::vector<GapSample> gaps{};
    // Recorded pauses (over a second, resumed without a stop message): the
    // lookup 50 ms before the resume, and the offset before the pause.
    std::vector<std::pair<std::int64_t, std::int64_t>> pauses{};
    // 100 ms of content past the newest write (a gap still open): the
    // lookup, and the newest write's end offset.
    std::pair<std::int64_t, std::int64_t> open_gap{};
    // After the run: the session reset and the hold fell back to the depth.
    std::chrono::nanoseconds hold_after_reset{};
    std::chrono::nanoseconds offset_after_reset{};
};

// The reported playout offset for content time `t`, from the write records.
[[nodiscard]] std::optional<std::int64_t> reported_offset_at(
    const std::vector<audio::WriteCompletion>& completions, std::int64_t t) {
    for (const auto& c : completions) {
        const auto start = c.scheduled.count - c.playout_offset.count;
        const auto end = c.scheduled_end.count - c.playout_end_offset.count;
        if (t < start || t >= end) { continue; }
        return c.playout_offset.count
            + (c.playout_end_offset.count - c.playout_offset.count) * (t - start) / std::max<std::int64_t>(1, end - start);
    }
    return std::nullopt;
}

// Window-9-style closed credit loop (see audio_pipeline_test run_playout_loop)
// through the real session, AvSink, render worker and router with the
// production wireless policy. Arrival stamps are the session clock. The phone
// releases chunks in groups of `burst`; a group arriving together is
// submitted before the receiver services any completion, so several chunks
// are really in flight at once. The replay advances a virtual arrival
// clock. The bounded wall-clock wait per group synchronizes the real worker
// thread and never represents phone or sink pacing.
template <typename RoundTrip>
[[nodiscard]] WorkerReplay replay_through_worker(std::int64_t seconds, RoundTrip round_trip_ms,
                                                 std::uint64_t burst = 1, std::uint64_t later_burst = 0,
                                                 std::int64_t burst_change_s = 0, bool adaptive = true) {
    constexpr std::int64_t kStart = 1'000'000'000;
    WorkerReplay replay;
    auto gate = std::make_shared<SinkGate>();
    CollectedTelemetry telemetry;
    auto completions = std::make_shared<std::vector<audio::WriteCompletion>>();
    auto config = quiet_wireless_config();
    if (!adaptive) { config.playout.adaptive_media = false; }
    config.on_write_completed = [completions](const audio::WriteCompletion& c) { completions->push_back(c); };
    audio::AudioRenderWorker audio{config, telemetry.callbacks(), fake_router(gate),
                                   audio::AudioRenderWorker::monotonic_now,
                                   audio::AudioRenderWorker::kDefaultAckReleaseDrainTimeout,
                                   audio::AudioCreditPolicy{audio::kWirelessCreditWindow}};
    if (!audio.ready()) { replay.failure = aa::ErrorCode::audio_sink_unavailable; return replay; }
    wr::Media media{audio};
    // As the receiver's main() wires it: the hold follows the audio offset, up to
    // the cap for the policy (#230: kLosslessVideoHoldCap).
    {
        std::chrono::milliseconds fallback{};
        bool follow = false;
        aa::tools::configure_video_hold(media.video, audio,
            {audio::kWirelessPlayoutDepth.count / 1'000'000, 0, std::nullopt}, follow, fallback);
    }
    SessionHarness h;
    h.start(media);
    const auto chunk = pcm_chunk_2048();
    std::deque<std::int64_t> acked_at;
    std::int64_t last_arrival = 0;
    std::deque<std::int64_t> frames;
    std::size_t unserviced = 0;
    std::size_t baseline = h.transport.sent_count();
    // Renders and acks everything submitted so far; each chunk must get its ack.
    const auto service = [&]() -> bool {
        if (unserviced == 0) { return true; }
        if (!audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2})) {
            replay.failure = aa::ErrorCode::timeout;
            return false;
        }
        if (auto serviced = app::service_audio_completions(h.session, audio); !serviced) {
            replay.failure = serviced.error().code();
            return false;
        }
        if (h.count_acks(baseline, 100, -7) != unserviced) {
            replay.failure = aa::ErrorCode::internal;
            return false;
        }
        unserviced = 0;
        baseline = h.transport.sent_count();
        return true;
    };
    EXPECT_FALSE(audio.playout_started());
    const auto change_chunk = static_cast<std::uint64_t>(burst_change_s * 1'000'000'000LL / kChunkNs);
    for (std::uint64_t k = 0;; ++k) {
        auto released = (k / burst) * burst + burst - 1;
        if (later_burst != 0 && k >= change_chunk) {
            const auto j = k - change_chunk;
            released = change_chunk + (j / later_burst) * later_burst + later_burst - 1;
        } else if (later_burst != 0) {
            released = std::min<std::uint64_t>(released, change_chunk - 1);
        }
        const auto captured = static_cast<std::int64_t>(released) * kChunkNs;
        std::int64_t sent = captured;
        if (acked_at.size() >= audio::kWirelessCreditWindow) {
            sent = std::max(sent, acked_at.front());
            acked_at.pop_front();
        }
        if (sent >= seconds * 1'000'000'000LL) { break; }
        const std::int64_t rtt = round_trip_ms(sent / 1'000'000'000LL) * 1'000'000LL;
        const std::int64_t arrival = std::max(last_arrival, kStart + sent + rtt / 2);
        if (arrival > last_arrival && !service()) { break; }
        if (arrival > last_arrival && last_arrival != 0) {
            // A video frame arriving with this chunk is held for the offset of
            // the audio it pairs with (content time = its own timestamp),
            // decided when the outlet checks it for release ~a hold later.
            frames.push_back(last_arrival);
            while (!frames.empty() && frames.front() + 200'000'000 <= arrival) {
                replay.holds.emplace_back(frames.front(),
                    media.video.presentation_delay_for(aa::core::Nanoseconds{frames.front()}));
                frames.pop_front();
            }
        }
        last_arrival = arrival;
        h.clock.set(aa::core::Nanoseconds{arrival});
        if (auto sent_ok = h.send_service(100, av_data_message(k, chunk)); !sent_ok) {
            replay.failure = sent_ok.error().code();
            break;
        }
        ++replay.chunks;
        ++unserviced;
        // The worker acks at arrival: the credit reaches the phone half a
        // round trip later.
        acked_at.push_back(arrival - kStart + (rtt - rtt / 2));
    }
    if (!replay.failure) { (void)service(); }
    replay.max_unacked_held = audio.max_unacked_held();
    replay.playout_offset = audio.current_playout_offset().count();
    EXPECT_EQ(audio.playout_started(), !completions->empty());
    replay.capped_holds = media.video.capped_holds();
    for (std::size_t i = 1; i < completions->size(); ++i) {
        const auto& a = (*completions)[i - 1];
        const auto& b = (*completions)[i];
        const auto a_end = a.scheduled_end.count - a.playout_end_offset.count;
        const auto b_start = b.scheduled.count - b.playout_offset.count;
        if (b_start - a_end < 5'000'000 || b_start < last_arrival - 8'000'000'000LL) { continue; }
        if (b_start - a_end > 1'000'000'000) {
            replay.pauses.emplace_back(
                audio.playout_offset_at(aa::core::Nanoseconds{b_start - 50'000'000}).count(),
                a.playout_end_offset.count);
            continue;
        }
        const auto t = a_end + (b_start - a_end) / 2;
        const auto expected = a.playout_end_offset.count
            + (b.playout_offset.count - a.playout_end_offset.count) * (t - a_end) / (b_start - a_end);
        replay.gaps.push_back({audio.playout_offset_at(aa::core::Nanoseconds{t}).count(), expected,
                               (b.playout_offset.count - a.playout_end_offset.count) * 1000 / (b_start - a_end)});
    }
    if (!completions->empty()) {
        const auto& last = completions->back();
        const auto end = last.scheduled_end.count - last.playout_end_offset.count;
        replay.open_gap = {audio.playout_offset_at(aa::core::Nanoseconds{end + 100'000'000}).count(),
                           last.playout_end_offset.count};
    }
    // P2-4: a new session drops the old session's offset; the hold falls back.
    audio.begin_session();
    replay.offset_after_reset = audio.playout_offset_at(aa::core::Nanoseconds{last_arrival});
    replay.hold_after_reset = media.video.presentation_delay_for(aa::core::Nanoseconds{last_arrival});
    audio.stop();
    if (auto finished = audio.finish(); !finished && !replay.failure) {
        replay.failure = finished.error().code();
    }
    if (audio.final_report()) { replay.stats = audio.final_report()->stats; }
    replay.media_timing = telemetry.of("media_timing");
    replay.underruns = telemetry.of("audio_playout_underrun");
    replay.anchors = telemetry.of("audio_playout_anchor");
    replay.completions = *completions;
    return replay;
}

constexpr std::array<std::int64_t, 27> kWindow9RoundTripMs{
    16, 13, 37, 29, 38, 42, 39, 28, 9, 12, 9, 9, 13, 38, 36, 39, 32, 14, 9, 11,
    11, 12, 26, 33, 57, 83, 35,
};

// Window 9's recorded round trips (and the 12:83 ms second that ended the live
// session `late`), then a synthetic 150 ms x 2 s spike: through the production
// wireless policy nothing is trimmed, nothing is silence and nothing fails.
TEST(WirelessAudioWorker, PlayoutReplaysWindow9AndASpikeLosslesslyThroughTheWorker) {
    const auto window9 = replay_through_worker(27, [](std::int64_t second) {
        return kWindow9RoundTripMs.at(static_cast<std::size_t>(std::clamp<std::int64_t>(second, 0, 26)));
    });
    ASSERT_FALSE(window9.failure) << aa::to_string(*window9.failure);
    EXPECT_GT(window9.chunks, 600U);
    EXPECT_EQ(window9.stats.frames_decoded, window9.chunks * 2048U);
    EXPECT_EQ(window9.stats.frames_trimmed, 0U);
    EXPECT_EQ(window9.stats.frames_silence, 0U);
    EXPECT_EQ(window9.stats.playout_underruns, 0U);
    EXPECT_EQ(window9.stats.frames_retained, window9.stats.frames_decoded);
    EXPECT_TRUE(window9.underruns.empty());
    // media_timing shows the buffer to the next live window.
    ASSERT_FALSE(window9.media_timing.empty());
    const auto& timing = window9.media_timing.back();
    EXPECT_NE(timing.find("\"frames_trimmed\":0,"), std::string::npos) << timing;
    EXPECT_NE(timing.find("\"frames_silence\":0,"), std::string::npos) << timing;
    EXPECT_NE(timing.find("\"frames_skipped\":0,"), std::string::npos) << timing;
    EXPECT_NE(timing.find("\"playout_target_ms\":120,"), std::string::npos) << timing;
    EXPECT_NE(timing.find("\"playout_underruns\":0,"), std::string::npos) << timing;
    EXPECT_NE(timing.find("\"credit_window\":4,"), std::string::npos) << timing;
    EXPECT_NE(timing.find("\"max_arrival_burst\":"), std::string::npos) << timing;
    EXPECT_NE(timing.find("\"playout_depth_ms\":"), std::string::npos) << timing;

    const auto spike = replay_through_worker(20, [](std::int64_t second) {
        return second >= 8 && second < 10 ? std::int64_t{150} : std::int64_t{20};
    });
    ASSERT_FALSE(spike.failure) << aa::to_string(*spike.failure);
    EXPECT_EQ(spike.stats.frames_trimmed, 0U);
    EXPECT_EQ(spike.stats.frames_silence, 0U);
    EXPECT_EQ(spike.stats.playout_underruns, 0U);
}

// A drought longer than the buffer underruns once, is logged, and the session
// keeps playing instead of failing `late`.
TEST(WirelessAudioWorker, PlayoutDroughtBeyondTheBufferUnderrunsAndContinues) {
    const auto replay = replay_through_worker(20, [](std::int64_t second) {
        return second == 8 ? std::int64_t{800} : std::int64_t{20};
    });
    ASSERT_FALSE(replay.failure) << aa::to_string(*replay.failure);
    EXPECT_GE(replay.stats.playout_underruns, 1U);
    EXPECT_GT(replay.stats.frames_skipped, 0U);
    ASSERT_FALSE(replay.underruns.empty());
    EXPECT_NE(replay.underruns.front().find("{\"event\":\"audio_playout_underrun\",\"underruns_lifetime\":1,"),
              std::string::npos) << replay.underruns.front();
    // Chunks kept arriving and playing after the underrun.
    EXPECT_GT(replay.stats.frames_retained, replay.stats.frames_decoded * 9 / 10);
}

// A/V alignment: the wireless receiver holds video for the audio playout depth
// by default, so both streams leave the receiver the same time after arrival.
TEST(WirelessAudioWorker, VideoDelayMatchesTheAudioPlayoutDepthByDefault) {
    // Before audio anchors, "match" holds video for the configured depth; the
    // runtime then follows the audio's playout offset (see the burst test).
    EXPECT_EQ(wr::video_delay(std::nullopt, 120), std::chrono::milliseconds{120});
    EXPECT_EQ(wr::video_delay(std::int64_t{0}, 120), std::chrono::milliseconds{0});
    EXPECT_EQ(wr::video_delay(std::nullopt, 0), std::chrono::milliseconds{0});
    const auto config = wr::audio_config();
    EXPECT_TRUE(config.playout.enabled);
    EXPECT_EQ(config.playout.depth, audio::kWirelessPlayoutDepth);
    EXPECT_EQ(wr::video_delay(std::nullopt, audio::kWirelessPlayoutDepth.count / 1'000'000),
              std::chrono::milliseconds{120});
    // Zero restores the arrival model.
    EXPECT_FALSE(wr::audio_config(audio::SinkBackend::pulse, aa::core::Nanoseconds{0},
                                  aa::core::Nanoseconds{0}).playout.enabled);
}


// DeepSeek F1 through the worker: the phone uses its credit window for real
// (groups of 3 arrive together and are held unacknowledged at once), and the
// production wireless policy still trims nothing and underruns never.
TEST(WirelessAudioWorker, PlayoutCoalescedBurstsThroughTheWorkerAreNotTrimmed) {
    const auto rtt = [](std::int64_t second) {
        return second >= 8 && second < 10 ? std::int64_t{120} : std::int64_t{20};
    };
    // Explicit 120 ms still places a three-chunk group two periods deeper.
    const auto fixed = replay_through_worker(20, rtt, 3, 0, 0, false);
    ASSERT_FALSE(fixed.failure) << aa::to_string(*fixed.failure);
    const double grouped = 120e6 + 2 * static_cast<double>(kChunkNs);
    EXPECT_NEAR(static_cast<double>(fixed.playout_offset), grouped, 2e6);

    // The extra 50 ms one-way delay makes the held interval 135 ms.
    // Only the PCM rate correction may move the audio clock beyond the group.
    const auto replay = replay_through_worker(20, rtt, 3);
    ASSERT_FALSE(replay.failure) << aa::to_string(*replay.failure);
    EXPECT_EQ(replay.stats.playout_target_max, aa::core::Nanoseconds{160'000'000});
    const double added = (static_cast<double>(replay.stats.frames_stretched)
                          - static_cast<double>(replay.stats.frames_compressed)) * 1e9 / 48000.0;
    EXPECT_GT(added, 0.0);
    EXPECT_NEAR(static_cast<double>(replay.playout_offset), grouped + added, 2e6);
    ASSERT_FALSE(replay.holds.empty());
    EXPECT_NEAR(static_cast<double>(replay.holds.back().second.count()), grouped + added, 2e6);
    EXPECT_EQ(replay.offset_after_reset.count(), 0);
    EXPECT_EQ(replay.hold_after_reset, std::chrono::milliseconds{120});
    EXPECT_GE(replay.max_unacked_held, 3U);
    EXPECT_GE(replay.stats.max_arrival_burst, 3U);
    EXPECT_EQ(replay.stats.frames_trimmed, 0U);
    EXPECT_EQ(replay.stats.frames_silence, 0U);
    EXPECT_EQ(replay.stats.playout_underruns, 0U);
    ASSERT_FALSE(replay.media_timing.empty());
    EXPECT_NE(replay.media_timing.back().find("\"max_unacked_held\":3,"), std::string::npos)
        << replay.media_timing.back();
}

// DeepSeek F3: every re-anchor that skips time is logged with its size, so a
// huge forward jump is visible; a resume after a pause is still intended.
TEST(WirelessAudioWorker, PlayoutResumeSkipsAreLoggedWithTheirSize) {
    const auto replay = replay_through_worker(12, [](std::int64_t second) {
        return second == 5 ? std::int64_t{4000} : std::int64_t{20};
    });
    ASSERT_FALSE(replay.failure) << aa::to_string(*replay.failure);
    EXPECT_GE(replay.stats.playout_anchors, 2U);
    ASSERT_GE(replay.anchors.size(), 2U);
    EXPECT_NE(replay.anchors.front().find("{\"event\":\"audio_playout_anchor\",\"reason\":\"start\",\"skipped_ms\":0,"),
              std::string::npos) << replay.anchors.front();
    bool resumed = false;
    for (const auto& line : replay.anchors) {
        if (line.find("\"reason\":\"resume\"") == std::string::npos) { continue; }
        resumed = true;
        // N3: the record carries the skip's real size (a ~2 s hole here).
        const std::regex skipped{R"("skipped_ms":([0-9.]+))"};
        std::smatch match;
        ASSERT_TRUE(std::regex_search(line, match, skipped)) << line;
        EXPECT_GT(std::stod(match[1].str()), 1000.0) << line;
    }
    EXPECT_TRUE(resumed);
}

// Neon P1-2: with a credit window the phone holds all N permits. While the
// sink is blocked it may send every one of them; none may be refused (a
// refusal is ipc_queue_full, which ends the session). Saturate guidance
// (6400 B = one 200 ms envelope), media bytes (19200 B envelopes) and the
// media slot cap (small chunks) with a phone that sends exactly what its
// permits allow and counts the acks it gets back.
//
// Guidance and media bytes run the production (lossless, #230) policy, which
// grants on receipt until the time-based queue is full (5.2 s: 26 prompts, 52
// 100 ms packets, both under the 64 sent). The slot cap only binds under the
// #182 drift rules: lossless playout coalesces small packets and sizes its slots
// by time, so 400 B packets run into its byte limit first (2,496 of them) and
// would never reach a slot limit. That case is pinned to the drift rules, whose
// per-packet slots and stop-and-wait credit it was written for. Every case must
// end with the phone out of permits, so the queue really was saturated.
TEST(WirelessAudioWorker, CreditWindowSaturationWithABlockedSinkNeverRefusesALegalChunk) {
    struct Case final {
        proto::ChannelRole role;
        std::size_t bytes;
        const char* label;
        bool drift_rules;
    };
    for (const auto& c : {Case{proto::ChannelRole::guidance_audio, 6400, "guidance", false},
                          Case{proto::ChannelRole::media_audio, 19200, "media bytes", false},
                          Case{proto::ChannelRole::media_audio, 400, "media slots", true}}) {
        auto gate = std::make_shared<SinkGate>();
        gate->block_write_index = 1;
        audio::AudioRenderWorker audio{c.drift_rules ? quiet_drift_rules_config() : quiet_wireless_config(),
                                       {}, fake_router(gate),
                                       audio::AudioRenderWorker::monotonic_now,
                                       audio::AudioRenderWorker::kDefaultAckReleaseDrainTimeout,
                                       audio::AudioCreditPolicy{audio::kWirelessCreditWindow}};
        ASSERT_TRUE(audio.ready());
        EXPECT_EQ(audio.lossless(), !c.drift_rules) << c.label;
        const std::vector<std::byte> payload(c.bytes, std::byte{0x10});
        std::uint64_t permits = audio::kWirelessCreditWindow;
        std::uint64_t sent = 0;
        bool refused = false;
        for (std::uint64_t k = 0; k < 64 && permits > 0; ++k) {
            const proto::MessageHeader header{c.role, k, aa::core::Nanoseconds{1'000'000'000LL + static_cast<std::int64_t>(k) * 1'000'000}};
            const auto submitted = audio.submit({header, payload}, {c.role, 0, k + 1, 1});
            if (!submitted) { refused = true; break; }
            ++sent;
            --permits;
            if (k == 0) { ASSERT_TRUE(gate->wait_entered(1)); }
            while (audio.take_completion()) { ++permits; }
        }
        EXPECT_FALSE(refused) << c.label << ": legal chunk " << sent + 1 << " refused";
        // The phone used its whole window before it stalled on withheld credit:
        // the queue was full, not the loop's end.
        EXPECT_GE(sent, audio::kWirelessCreditWindow) << c.label;
        EXPECT_EQ(permits, 0U) << c.label << ": " << sent << " sent without saturating the queue";
        gate->release();
        ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
        audio.stop();
        EXPECT_TRUE(audio.finish()) << c.label;
    }
}


// #230: the production wireless worker queues lossless playout by time with the
// credit window's permits on top. While the sink is blocked the phone sends as
// fast as its permits allow; every packet must be acknowledged on receipt until
// the queue holds a stall the sink recovers from (emergency bound + write
// deadline, 4 s) plus wired's margin (one 200 ms envelope). Before, the four
// reserved permits ate into that: credits went out on receipt for 97 A26 chunks
// (4.14 s), 40 packets of 100 ms media (4.0 s) and 18 prompts (3.6 s).
TEST(WirelessAudioWorker, LosslessQueueKeepsTheWholeStallBudgetUnderTheCreditWindow) {
    struct Case final {
        proto::ChannelRole role;
        std::size_t bytes;
        std::int64_t packet_ns;
        const char* label;
    };
    for (const auto& c : {Case{proto::ChannelRole::media_audio, 8192, kChunkNs, "A26 media"},
                          Case{proto::ChannelRole::media_audio, 19200, 100'000'000, "100 ms media"},
                          Case{proto::ChannelRole::guidance_audio, 6400, 200'000'000, "guidance"}}) {
        SCOPED_TRACE(c.label);
        auto gate = std::make_shared<SinkGate>();
        gate->block_write_index = 1;
        const auto config = quiet_wireless_config();
        audio::AudioRenderWorker audio{config, {}, fake_router(gate),
                                       audio::AudioRenderWorker::monotonic_now,
                                       audio::AudioRenderWorker::kDefaultAckReleaseDrainTimeout,
                                       audio::AudioCreditPolicy{audio::kWirelessCreditWindow}};
        ASSERT_TRUE(audio.ready());
        ASSERT_TRUE(audio.lossless());
        const std::vector<std::byte> payload(c.bytes, std::byte{0x10});
        const auto base = audio::AudioRenderWorker::monotonic_now().count;
        std::uint64_t permits = audio::kWirelessCreditWindow;
        std::uint64_t sent = 0;
        std::uint64_t granted = 0;
        for (std::uint64_t k = 0; k < 400 && permits > 0; ++k) {
            const proto::MessageHeader header{c.role, k, aa::core::Nanoseconds{base}};
            ASSERT_TRUE(audio.submit({header, payload}, {c.role, 0, k + 1, 1})) << "packet " << k;
            ++sent;
            --permits;
            if (k == 0) { ASSERT_TRUE(gate->wait_entered(1)); }
            while (audio.take_completion()) { ++permits; ++granted; }
            // Granted on receipt: the phone never waits while the queue has room.
            if (permits == 0) { break; }
        }
        const auto budget = config.playout.emergency_backlog.count
            + std::int64_t{config.sink_write_timeout.count} * 1'000'000 + 200'000'000;
        EXPECT_GE(static_cast<std::int64_t>(granted) * c.packet_ns, budget)
            << granted << " of " << sent << " acknowledged";
        gate->release();
        audio.stop();
        EXPECT_TRUE(audio.finish());
    }
}

// #230 review P2-1: a lossless stop plays out what was accepted only if that
// leaves the next stream room. The phone gets its whole credit window (4) back
// at the stop and may send 4 envelopes before any ACK, and each one is admitted
// only with room for the rest of the window reserved; a stop that kept room for
// just 2 refused the new stream's first legal chunk (ipc_queue_full, which ends
// the session) with 4.4 to 4.8 s of guidance queued. At every depth up to a
// full queue, all 4 must be admitted, and the old stream must be preserved
// whenever at least credit_window_ envelopes remain free (exact-fit boundary)
// and discarded when one fewer envelope remains (exact-fit minus one).
TEST(WirelessAudioWorker, LosslessStopLeavesTheNextStreamItsWholeCreditWindow) {
    struct Case final {
        proto::ChannelRole role;
        std::size_t bytes;
        std::uint64_t full; // packets the 5.2 s queue holds
        const char* label;
    };
    for (const auto& c : {Case{proto::ChannelRole::guidance_audio, 6400, 26, "guidance"},
                          Case{proto::ChannelRole::media_audio, 19200, 52, "100 ms media"}}) {
        const auto exact_fit = c.full - audio::kWirelessCreditWindow;
        for (std::uint64_t depth = c.full - 10; depth <= c.full; ++depth) {
            SCOPED_TRACE(std::string{c.label} + ", " + std::to_string(depth) + " packets queued");
            auto gate = std::make_shared<SinkGate>();
            gate->block_write_index = 1;
            CollectedTelemetry telemetry;
            audio::AudioRenderWorker audio{quiet_wireless_config(), telemetry.callbacks(),
                                           fake_router(gate),
                                           audio::AudioRenderWorker::monotonic_now,
                                           audio::AudioRenderWorker::kDefaultAckReleaseDrainTimeout,
                                           audio::AudioCreditPolicy{audio::kWirelessCreditWindow}};
            ASSERT_TRUE(audio.ready());
            ASSERT_TRUE(audio.lossless());
            const std::vector<std::byte> payload(c.bytes, std::byte{0x10});
            const auto base = audio::AudioRenderWorker::monotonic_now().count;
            std::uint64_t permits = audio::kWirelessCreditWindow;
            std::uint64_t sequence = 0;
            for (std::uint64_t k = 0; k < depth && permits > 0; ++k) {
                const proto::MessageHeader header{c.role, ++sequence, aa::core::Nanoseconds{base}};
                ASSERT_TRUE(audio.submit({header, payload}, {c.role, 0, sequence, 1})) << "packet " << k;
                --permits;
                if (k == 0) { ASSERT_TRUE(gate->wait_entered(1)); }
                while (audio.take_completion()) { ++permits; }
            }
            ASSERT_EQ(sequence, depth);
            // AV_STOP, then the next stream at once: the phone holds the whole window again.
            audio.invalidate(c.role, 1);
            const auto discarded = telemetry.of("audio_stop_discarded");
            if (depth <= exact_fit) {
                EXPECT_TRUE(discarded.empty())
                    << "stop discarded old stream with " << (c.full - depth)
                    << " envelopes free: " << discarded.front();
            } else {
                ASSERT_EQ(discarded.size(), 1U)
                    << "stop kept old stream with only " << (c.full - depth) << " envelopes free";
                EXPECT_NE(discarded.front().find("\"chunks\":" + std::to_string(depth) + "}"),
                          std::string::npos)
                    << discarded.front();
            }
            std::uint64_t admitted = 0;
            for (std::uint64_t k = 0; k < audio::kWirelessCreditWindow; ++k) {
                const proto::MessageHeader header{c.role, ++sequence, aa::core::Nanoseconds{base}};
                const auto submitted = audio.submit({header, payload}, {c.role, 1, sequence, 1});
                EXPECT_TRUE(submitted) << "legal chunk " << k + 1 << " of the next stream: "
                                       << aa::to_string(submitted.error().code());
                if (!submitted) { break; }
                ++admitted;
            }
            EXPECT_EQ(admitted, audio::kWirelessCreditWindow);
            gate->release();
            audio.stop();
            EXPECT_TRUE(audio.finish());
        }
    }
}

// #230: Wi-Fi delivers in bursts. A drought longer than the buffer underruns;
// the phone's backlog then arrives at once. The production wireless policy plays
// every sample of it (nothing trimmed, shed, padded or caught up, and nothing
// past the emergency bound): the buffer deepens instead, the writes report the
// deeper offset and it drains by the rate correction. The #182 drift rules shed
// the backlog at 30% of each chunk.
TEST(WirelessAudioWorker, LosslessPlayoutKeepsEveryFrameOfABurstAfterADrought) {
    for (const std::int64_t drought_ms : {300, 600}) {
        for (const std::uint64_t group : {1U, 4U}) {
            SCOPED_TRACE(std::to_string(drought_ms) + " ms drought, groups of " + std::to_string(group));
            const auto replay = replay_through_worker(40, [&](std::int64_t second) {
                return second == 8 ? drought_ms : std::int64_t{20};
            }, group);
            ASSERT_FALSE(replay.failure) << aa::to_string(*replay.failure);
            const auto& stats = replay.stats;
            EXPECT_EQ(stats.frames_decoded, replay.chunks * 2048U);
            EXPECT_EQ(stats.frames_trimmed, 0U);
            EXPECT_EQ(stats.frames_shed, 0U);
            EXPECT_EQ(stats.frames_padded, 0U);
            EXPECT_EQ(stats.frames_caught_up, 0U);
            EXPECT_EQ(stats.playout_overflows, 0U);
            EXPECT_EQ(stats.frames_overflowed, 0U);
            // Every decoded frame was written, only played at another rate.
            EXPECT_EQ(stats.frames_decoded + stats.frames_stretched,
                      stats.frames_retained + stats.frames_compressed);
            EXPECT_GE(stats.playout_underruns, 1U);
            // The backlog became latency, which the writes report ...
            std::int64_t deepest = 0;
            for (const auto& c : replay.completions) {
                deepest = std::max({deepest, c.playout_offset.count, c.playout_end_offset.count});
            }
            EXPECT_GT(deepest, audio::kWirelessPlayoutDepth.count + 2 * kChunkNs) << deepest;
            // ... and the rate correction drains it while the phone plays on.
            EXPECT_GT(stats.frames_compressed, 0U);
            EXPECT_LT(replay.playout_offset, deepest);
            ASSERT_FALSE(replay.media_timing.empty());
            const auto& timing = replay.media_timing.back();
            EXPECT_NE(timing.find("\"frames_trimmed\":0,"), std::string::npos) << timing;
            EXPECT_NE(timing.find("\"frames_shed\":0,"), std::string::npos) << timing;
            EXPECT_NE(timing.find("\"frames_padded\":0,"), std::string::npos) << timing;
            EXPECT_NE(timing.find("\"playout_overflows\":0,\"frames_overflowed\":0"), std::string::npos) << timing;
            // The video hold is the offset of the audio each frame pairs with,
            // the deeper one included.
            std::size_t compared = 0;
            for (const auto& [content, hold] : replay.holds) {
                const auto reported = reported_offset_at(replay.completions, content);
                if (!reported) { continue; }
                ++compared;
                EXPECT_NEAR(static_cast<double>(hold.count()), static_cast<double>(*reported), 2e6) << content;
            }
            EXPECT_GT(compared, replay.holds.size() / 2);
        }
    }
}

// #230: the emergency bound is wireless's too. A burst whose last frames would
// play more than 2 s after their content time loses exactly those, counted as
// overflow and nothing else; up to the bound nothing is lost. The router with the
// production wireless policy; chunk n of a burst is 120 ms + n x 42.67 ms deep.
TEST(WirelessAudioWorker, LosslessPlayoutCutsOnlyBeyondTheEmergencyBound) {
    auto config = quiet_wireless_config();
    ASSERT_EQ(config.playout.emergency_backlog, aa::core::Nanoseconds{2'000'000'000LL});
    auto gate = std::make_shared<SinkGate>();
    auto opened = audio::detail::open_router_with_sink_for_test(config, std::make_unique<GatedAudioSink>(gate));
    ASSERT_TRUE(opened);
    auto router = std::move(opened).value();
    // Current stamps: overdue audio is placed on the current clock.
    const auto arrival = audio::AudioRenderWorker::monotonic_now().count + 3'600'000'000'000LL;
    const auto chunk = pcm_chunk_2048();
    std::uint64_t sequence = 0;
    const auto media = [&] {
        const proto::MessageHeader header{proto::ChannelRole::media_audio, ++sequence, aa::core::Nanoseconds{arrival}};
        if (!router.submit({header, chunk})) { return false; }
        for (int i = 0; i < 1024; ++i) {
            auto stepped = router.render_step();
            if (!stepped) { return false; }
            if (!stepped.value().pending) { return true; }
        }
        return false;
    };
    // 120 + 43 x 42.67 = 1,955 ms: the 44th chunk still ends within 2 s.
    for (int k = 0; k < 44; ++k) { ASSERT_TRUE(media()) << k; }
    EXPECT_EQ(router.report().stats.playout_overflows, 0U);
    EXPECT_EQ(router.report().stats.frames_trimmed, 0U);
    EXPECT_EQ(router.report().stats.frames_shed, 0U);
    for (int k = 0; k < 8; ++k) { ASSERT_TRUE(media()) << k; }
    const auto& stats = router.report().stats;
    EXPECT_GT(stats.playout_overflows, 0U);
    EXPECT_GT(stats.frames_overflowed, 6U * 2048U);
    EXPECT_EQ(stats.frames_trimmed, stats.frames_overflowed);
    EXPECT_EQ(stats.frames_shed, 0U);
    EXPECT_EQ(stats.frames_padded, 0U);
    EXPECT_EQ(stats.frames_caught_up, 0U);
    EXPECT_EQ(stats.frames_decoded, stats.frames_retained + stats.frames_trimmed);
    // What is kept is two seconds deep at most.
    // (2 s less the 120 ms depth the burst started from, at 48 kHz).
    EXPECT_GT(stats.frames_output, 90'000U);
    EXPECT_LE(*stats.playout_depth_max, aa::core::Nanoseconds{2'000'000'000LL + kChunkNs});
}

TEST(WirelessAudioWorker, FirstTimedWriteSeedsTheMappingAndPeekDoesNotConsumeIt) {
    auto gate = std::make_shared<SinkGate>();
    std::atomic<std::int64_t> now{audio::AudioRenderWorker::monotonic_now().count};
    audio::AudioRenderWorker audio{quiet_wireless_config(), {}, fake_router(gate),
                                   [&] { return aa::core::Nanoseconds{now.load()}; }};
    ASSERT_TRUE(audio.ready());
    const auto role = proto::ChannelRole::media_audio;
    for (std::uint64_t seq = 1; seq <= 4; ++seq) {
        proto::MessageHeader header{role, seq, {now.load()}};
        header.peer_timestamp_us = static_cast<std::uint64_t>(now.load() / 1000);
        ASSERT_TRUE(audio.submit({header, pcm_chunk_2048()}, {role, 0, seq, 7}));
        ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
        if (seq < 4) { EXPECT_FALSE(audio.peek_media_mapping()); }
        now += kChunkNs;
    }
    const auto first = audio.peek_media_mapping();
    EXPECT_TRUE(first);
    EXPECT_EQ(audio.take_media_mapping(), first);
    EXPECT_FALSE(audio.peek_media_mapping());
    audio.stop();
    ASSERT_TRUE(audio.finish());
}

// #411 review: the covered audio slot of content that the write in flight
// holds is that write's planned slot, not the recorded history's. Before the
// first write returns the history is empty, and the slot came back as 0 ms
// for audio scheduled 120 ms out: a 10 ms video hold then cut off video
// arriving 100 ms after its content and retired its chain.
TEST(WirelessAudioWorker, CoveredSlotOfTheWriteInFlightIsItsPlannedSlot) {
    using namespace std::chrono_literals;
    auto gate = std::make_shared<SinkGate>();
    gate->block_write_index = 1;
    audio::AudioRenderWorker audio{quiet_wireless_config(), {}, fake_router(gate),
                                   audio::AudioRenderWorker::monotonic_now,
                                   audio::AudioRenderWorker::kDefaultAckReleaseDrainTimeout,
                                   audio::AudioCreditPolicy{audio::kWirelessCreditWindow}};
    ASSERT_TRUE(audio.ready());
    const auto role = proto::ChannelRole::media_audio;
    const aa::core::Nanoseconds content{audio::AudioRenderWorker::monotonic_now().count};
    ASSERT_TRUE(audio.submit({{role, 1, content}, pcm_chunk_2048()}, {role, 0, 1, 7}));
    ASSERT_TRUE(gate->wait_entered(1));
    // The write is in flight, well before its slot: nothing blocks it yet.
    const auto slot = audio.covered_playout_offset(content);
    ASSERT_TRUE(slot.has_value());
    EXPECT_GE(*slot, audio::kWirelessPlayoutDepth.count * 1ns - 1ms);
    EXPECT_LE(*slot, audio::kWirelessPlayoutDepth.count * 1ns + 1ms);
    // Content inside the same write: the slot that write plans for it.
    const auto later = audio.covered_playout_offset({content.count + kChunkNs / 2});
    ASSERT_TRUE(later.has_value());
    EXPECT_GE(*later, *slot - 1ms);
    // Past the write: no write holds it.
    EXPECT_FALSE(audio.covered_playout_offset({content.count + 2 * kChunkNs}).has_value());
    gate->release();
    ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + 2s));
    audio.stop();
    ASSERT_TRUE(audio.finish());
}

// #230, A/V: the deepest burst the phone can deliver over Wi-Fi is what it held
// back, its credit window (4 chunks) and its 341 ms capture buffer (8): 12 chunks
// at once, 120 ms + 11 x 42.67 ms = 589 ms deep. Lossless audio keeps them all,
// so the hold follows to that depth under the 700 ms cap and a frame waits for
// its audio. The production wireless worker, outlet and video hold wiring. The
// drift rules shed it toward 350 ms and capped the hold at 400 ms.
TEST(WirelessAudioWorker, LosslessVideoHoldFollowsTheDeepestPhoneBurst) {
    auto gate = std::make_shared<SinkGate>();
    audio::AudioRenderWorker audio{quiet_wireless_config(), {}, fake_router(gate),
                                   audio::AudioRenderWorker::monotonic_now,
                                   audio::AudioRenderWorker::kDefaultAckReleaseDrainTimeout,
                                   audio::AudioCreditPolicy{audio::kWirelessCreditWindow}};
    ASSERT_TRUE(audio.ready());
    wr::Media media{audio};
    auto now = std::chrono::steady_clock::time_point{} + std::chrono::seconds{400};
    aa::wired_receiver::VideoOutlet::IdrRecoveryHooks hooks;
    hooks.clock = [&] { return now; };
    media.video.set_idr_recovery(std::move(hooks));
    auto pair = videotest::make_pair(ipc::NegotiatedLimits{});
    ASSERT_TRUE(pair);
    media.video.install(std::move(pair.value().producer));
    std::chrono::milliseconds fallback{};
    bool follow = false;
    aa::tools::configure_video_hold(media.video, audio,
        {audio::kWirelessPlayoutDepth.count / 1'000'000, 0, std::nullopt}, follow, fallback);
    ASSERT_TRUE(follow);
    EXPECT_EQ(fallback, std::chrono::milliseconds{120});
    const auto chunk = pcm_chunk_2048();
    const auto role = proto::ChannelRole::media_audio;
    const auto arrival = audio::AudioRenderWorker::monotonic_now().count;
    for (std::uint64_t seq = 1; seq <= 12; ++seq) {
        ASSERT_TRUE(audio.submit({{role, seq, {arrival + static_cast<std::int64_t>(seq) * 1'000'000}}, chunk},
                                 {role, 0, seq, 7}));
    }
    ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
    // On-cadence chunks let the slewed report reach the full depth.
    std::int64_t content = 0;
    for (std::uint64_t seq = 13; seq <= 60; ++seq) {
        content = arrival + 12'000'000 + static_cast<std::int64_t>(seq - 12) * kChunkNs;
        ASSERT_TRUE(audio.submit({{role, seq, {content}}, chunk}, {role, 0, seq, 7}));
        ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
        if (audio.playout_offset_at({content}) > std::chrono::milliseconds{560}) { break; }
    }
    ASSERT_GT(audio.playout_offset_at({content}), std::chrono::milliseconds{560});
    ASSERT_LT(audio.playout_offset_at({content}), std::chrono::milliseconds{600});
    ASSERT_TRUE(media.video.on_message({{proto::ChannelRole::video, 1, {content}}, wiredtest::kVideoIdr}));
    now += std::chrono::milliseconds{540};
    ASSERT_TRUE(media.video.release_held());
    EXPECT_EQ(media.video.delayed_units(), 1U); // still held: its audio plays later
    now += std::chrono::milliseconds{60};
    ASSERT_TRUE(media.video.release_held());
    EXPECT_EQ(media.video.delayed_units(), 0U);
    EXPECT_EQ(media.video.capped_holds(), 0U);
    audio.stop();
    ASSERT_TRUE(audio.finish());
    ASSERT_TRUE(audio.final_report());
    EXPECT_EQ(audio.final_report()->stats.frames_shed, 0U);
    EXPECT_EQ(audio.final_report()->stats.frames_trimmed, 0U);
}

// R3 / Neon P2-5: the hold must be the offset of the audio the frame pairs
// with (the write whose content interval holds the frame's timestamp), also
// while the offset moves: the phone changes from single chunks to groups of 4
// mid-run, so the offset climbs by three chunk periods and is absorbed at half
// rate. Sampling the newest write instead held frames for later audio.
TEST(WirelessAudioWorker, VideoHoldIsTheOffsetOfTheAudioItPairsWithWhileTheOffsetMoves) {
    const auto replay = replay_through_worker(16, [](std::int64_t) { return std::int64_t{20}; }, 1, 4, 6);
    ASSERT_FALSE(replay.failure) << aa::to_string(*replay.failure);
    std::size_t compared = 0;
    std::int64_t worst = 0;
    std::int64_t lowest = INT64_MAX;
    std::int64_t highest = 0;
    for (const auto& [content, hold] : replay.holds) {
        const auto reported = reported_offset_at(replay.completions, content);
        if (!reported) { continue; }
        ++compared;
        worst = std::max(worst, std::abs(hold.count() - *reported));
        lowest = std::min(lowest, *reported);
        highest = std::max(highest, *reported);
    }
    EXPECT_GT(compared, 150U);
    EXPECT_LE(worst, 2'000'000) << "hold differs from the paired audio's reported offset";
    // The offset really moved (by three chunk periods).
    EXPECT_GT(highest - lowest, 100'000'000);
}

// #255: a real A26 Wi-Fi capture (phone timestamps and receiver arrivals of its
// video and media audio) through the production session, AvSink, audio worker
// and router and VideoOutlet, with arrival pacing and with phone pacing.
struct CaptureRow final {
    int role;
    std::int64_t phone_step_us;
    std::int64_t arrival_step_us;
};
constexpr CaptureRow kA26WifiCapture[] = {
#include "a26_wifi_pts.inc"
};

struct PacedReplay final {
    std::optional<aa::ErrorCode> failure{};
    struct Release final {
        std::int64_t stamp;
        std::int64_t at;
        std::uint64_t frame{}; // the outlet's ingress frame id: 1 + its index in video_phone_us
    };
    std::vector<Release> releases{};
    std::vector<audio::WriteCompletion> completions{};
    std::vector<std::vector<std::byte>> pcm{};
    std::optional<aa::wired_receiver::VideoContentClock::Stats> pacing{};
    std::uint64_t missed_slots{};
    std::uint64_t late_releases{};
    std::uint64_t capped{};
    std::size_t sent{};
    std::string role_offset_ms{};
    // For the independent same-peer-time skew: the phone time of each frame's
    // and each audio chunk's content (a frame's even when the link sent another
    // or none), and every av_role_offset_ms the outlet logged, when it did.
    std::vector<std::uint64_t> video_phone_us{};
    std::vector<std::uint64_t> audio_phone_us{};
    std::vector<std::pair<std::int64_t, std::string>> role_offsets{};
};

// What the link does to a captured video frame arriving `at` ns into the capture.
struct VideoHop final {
    bool arrives{true};
    std::int64_t late{};                  // extra delay
    std::optional<std::uint64_t> phone_us{}; // the timestamp it carries instead
    bool new_session{};                   // AvSinkStart of a new session before it
    bool fresh_key{};                     // carries SPS + PPS + IDR (a self-configuring key)
};
using VideoLink = std::function<VideoHop(std::int64_t at, std::uint64_t phone_us)>;

// What the link does to a captured audio chunk arriving `at` ns into the
// capture: its extra delay, or nothing (it never arrives).
using AudioLink = std::function<std::optional<std::int64_t>(std::int64_t at)>;

// The phone time a captured audio chunk carries instead.
using AudioPhone = std::function<std::uint64_t(std::int64_t at, std::uint64_t phone_us)>;

// `rows` limits the capture.
[[nodiscard]] PacedReplay replay_capture(bool pacing, const AudioLink& audio_link = {},
                                         std::size_t rows = std::size(kA26WifiCapture),
                                         const VideoLink& video_link = {},
                                         const AudioPhone& audio_phone = {},
                                         std::optional<std::int64_t> video_delay_ms = std::nullopt) {
    using SteadyPoint = std::chrono::steady_clock::time_point;
    PacedReplay replay;
    auto gate = std::make_shared<SinkGate>();
    auto completions = std::make_shared<std::vector<audio::WriteCompletion>>();
    auto config = quiet_wireless_config();
    config.on_write_completed = [completions](const audio::WriteCompletion& c) { completions->push_back(c); };
    audio::AudioRenderWorker audio{config, {}, fake_router(gate), audio::AudioRenderWorker::monotonic_now,
                                   audio::AudioRenderWorker::kDefaultAckReleaseDrainTimeout,
                                   audio::AudioCreditPolicy{audio::kWirelessCreditWindow}};
    wr::Media media{audio};
    std::int64_t now_ns = 1'000'000'000;
    aa::wired_receiver::VideoOutlet::IdrRecoveryHooks hooks;
    hooks.clock = [&] { return SteadyPoint{std::chrono::nanoseconds{now_ns}}; };
    media.video.set_idr_recovery(std::move(hooks));
    std::chrono::milliseconds fallback{};
    bool follow = false;
    aa::tools::configure_video_hold(media.video, audio,
        {audio::kWirelessPlayoutDepth.count / 1'000'000, 0, video_delay_ms, pacing}, follow, fallback);
    auto pair = videotest::make_pair(ipc::NegotiatedLimits{});
    if (!audio.ready() || !pair) { replay.failure = aa::ErrorCode::internal; return replay; }
    media.video.install(std::move(pair.value().producer));
    SessionHarness h;
    h.start(media);
    const auto chunk = pcm_chunk_2048();
    std::uint64_t reports = 0;
    const auto sample = [&] {
        auto [count, value] = media.video.role_offset_report();
        if (count != reports) { replay.role_offsets.emplace_back(now_ns, std::move(value)); }
        reports = count;
    };
    const auto step_to = [&](std::int64_t until) {
        for (;;) {
            if (auto released = media.video.release_held(); !released) { return false; }
            sample();
            for (;;) {
                const auto received = pair.value().consumer.receive(aa::core::Milliseconds{0});
                if (!received || received.value() != ipc::ReceiveStatus::complete) { break; }
                const auto& unit = pair.value().consumer.access_unit();
                replay.releases.push_back({static_cast<std::int64_t>(unit.timestamp_ns), now_ns, unit.frame});
            }
            if (now_ns >= until) { return true; }
            now_ns = std::min(until, now_ns + 1'000'000);
        }
    };
    struct Message final {
        bool video;
        std::uint64_t phone_us;
        std::int64_t arrival;
        std::uint64_t sent_us{};
        bool new_session{};
        bool fresh_key{};
    };
    std::vector<Message> messages;
    std::size_t used = 0;
    std::int64_t last_audio = 0;
    std::int64_t last_video = 0;
    Message next{false, 131'170'409'245, now_ns};
    for (const auto& row : kA26WifiCapture) {
        if (used++ == rows) { break; }
        next.video = row.role == 0;
        next.phone_us += static_cast<std::uint64_t>(row.phone_step_us);
        next.arrival += row.arrival_step_us * 1'000;
        auto message = next;
        message.sent_us = next.phone_us;
        if (!next.video && audio_link) {
            const auto late = audio_link(next.arrival - 1'000'000'000);
            if (!late) { continue; }
            // One role's stream is in order.
            message.arrival = last_audio = std::max(last_audio, next.arrival + *late);
        }
        if (!next.video && audio_phone) {
            message.sent_us = audio_phone(next.arrival - 1'000'000'000, next.phone_us);
        }
        if (next.video && video_link) {
            const auto hop = video_link(next.arrival - 1'000'000'000, next.phone_us);
            if (!hop.arrives) { continue; }
            message.arrival = last_video = std::max(last_video, next.arrival + hop.late);
            message.sent_us = hop.phone_us.value_or(next.phone_us);
            message.new_session = hop.new_session;
            message.fresh_key = hop.fresh_key;
        }
        messages.push_back(message);
    }
    std::stable_sort(messages.begin(), messages.end(),
                     [](const Message& a, const Message& b) { return a.arrival < b.arrival; });
    std::int32_t video_session = 1;
    // What a phone sends after an IDR request: SPS, PPS and the IDR slice.
    static const std::vector<std::byte> kFreshKey = [] {
        std::vector<std::byte> out;
        for (const int b : {0, 0, 0, 1, 0x67, 0x42, 0x00, 0x1F, 0, 0, 0, 1, 0x68, 0xCE, 0x3C, 0x80}) {
            out.push_back(static_cast<std::byte>(b));
        }
        out.insert(out.end(), wiredtest::kVideoIdr.begin(), wiredtest::kVideoIdr.end());
        return out;
    }();
    for (const auto& [video, phone_us, arrival, sent_us, new_session, fresh_key] : messages) {
        if (!step_to(arrival)) { replay.failure = aa::ErrorCode::internal; break; }
        h.clock.set(aa::core::Nanoseconds{arrival});
        if (new_session
            && !h.send_service(99, proto::encode(proto::AvSinkStart{++video_session, 0}).value())) {
            replay.failure = aa::ErrorCode::internal;
            break;
        }
        const auto& payload = !video ? chunk : fresh_key ? kFreshKey : wiredtest::kVideoIdr;
        const auto sent = h.send_service(video ? 99 : 100, av_data_message(sent_us, payload));
        if (!sent) { replay.failure = sent.error().code(); break; }
        sample();
        (video ? replay.video_phone_us : replay.audio_phone_us).push_back(phone_us);
        if (video) { ++replay.sent; continue; }
        if (!audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2})
            || !app::service_audio_completions(h.session, audio)) {
            replay.failure = aa::ErrorCode::timeout;
            break;
        }
    }
    replay.role_offset_ms = media.video.role_offset_ms();
    if (!replay.failure && !step_to(now_ns + 1'000'000'000)) { replay.failure = aa::ErrorCode::internal; }
    replay.pacing = media.video.pacing_stats();
    replay.missed_slots = media.video.missed_slots();
    replay.late_releases = media.video.late_releases();
    replay.capped = media.video.capped_holds();
    audio.stop();
    if (!audio.finish() && !replay.failure) { replay.failure = aa::ErrorCode::internal; }
    replay.completions = *completions;
    replay.pcm = gate->pcm;
    return replay;
}

struct PacingSummary final {
    std::int64_t gap_p50{}, gap_p90{}, gap_p99{}, gap_max{}; // us
    std::size_t gaps_over_100ms{};
    std::size_t frames{}, unpainted{};
    std::int64_t skew_p1{}, skew_p50{}, skew_p99{}, skew_min{}, skew_max{}; // us
    std::size_t pairs{};
};

// After the first 10 s. A frame is never painted when the next one leaves
// within the same 60 Hz refresh. The pairs are aa_drive_smoke.av_pairs': a
// painted frame against the write whose content interval holds its stamp, with
// the paint (9 ms) and sink (2 ms) times of test_playout_av_alignment.py.
[[nodiscard]] PacingSummary summarize(const PacedReplay& replay) {
    PacingSummary out;
    constexpr std::int64_t kFrom = 11'000'000'000;
    constexpr std::int64_t kRefresh = 16'666'667;
    std::vector<std::int64_t> gaps;
    std::vector<std::int64_t> skews;
    const auto rank = [](std::vector<std::int64_t>& v, std::size_t per_mille) {
        std::sort(v.begin(), v.end());
        return v.empty() ? 0 : v[std::min(v.size() - 1, v.size() * per_mille / 1000)] / 1'000;
    };
    for (std::size_t i = 1; i < replay.releases.size(); ++i) {
        const auto& frame = replay.releases[i];
        if (frame.at < kFrom) { continue; }
        ++out.frames;
        const auto gap = frame.at - replay.releases[i - 1].at;
        gaps.push_back(gap);
        out.gaps_over_100ms += gap > 100'000'000 ? 1U : 0U;
        if (i + 1 < replay.releases.size() && replay.releases[i + 1].at / kRefresh == frame.at / kRefresh) {
            ++out.unpainted;
            continue;
        }
        const auto next = std::upper_bound(replay.completions.begin(), replay.completions.end(), frame.stamp,
            [](std::int64_t t, const audio::WriteCompletion& c) {
                return t < c.scheduled.count - c.playout_offset.count;
            });
        if (next == replay.completions.begin()) { continue; }
        const auto& write = *(next - 1);
        if (frame.stamp >= write.scheduled_end.count - write.playout_end_offset.count) { continue; }
        skews.push_back((frame.at + 9'000'000 - frame.stamp) - (write.playout_offset.count + 2'000'000));
    }
    out.pairs = skews.size();
    out.gap_p50 = rank(gaps, 500);
    out.gap_p90 = rank(gaps, 900);
    out.gap_p99 = rank(gaps, 990);
    out.gap_max = rank(gaps, 1000);
    out.skew_p1 = rank(skews, 10);
    out.skew_p50 = rank(skews, 500);
    out.skew_p99 = rank(skews, 990);
    out.skew_min = rank(skews, 0);
    out.skew_max = rank(skews, 1000);
    return out;
}

std::ostream& operator<<(std::ostream& out, const PacingSummary& s) {
    return out << "release gap us p50/p90/p99/max " << s.gap_p50 << '/' << s.gap_p90 << '/' << s.gap_p99 << '/'
               << s.gap_max << ", over 100 ms " << s.gaps_over_100ms << ", unpainted " << s.unpainted << " of "
               << s.frames << ", A/V pairs " << s.pairs << " us min/p1/p50/p99/max " << s.skew_min << '/'
               << s.skew_p1 << '/' << s.skew_p50 << '/' << s.skew_p99 << '/' << s.skew_max;
}

TEST(WirelessAudioWorker, PhonePacingSmoothsARealWifiCaptureAndLeavesTheAudioAlone) {
    const auto arrival = replay_capture(false);
    const auto phone = replay_capture(true);
    ASSERT_FALSE(arrival.failure) << aa::to_string(*arrival.failure);
    ASSERT_FALSE(phone.failure) << aa::to_string(*phone.failure);
    const auto before = summarize(arrival);
    const auto after = summarize(phone);
    std::cout << "arrival: " << before << "\nphone:   " << after << ", missed slots " << phone.missed_slots
              << ", resets " << phone.pacing->resets << '\n';
    // Nothing is dropped, every release is in order and none is a late release.
    EXPECT_EQ(arrival.releases.size(), arrival.sent);
    ASSERT_EQ(phone.releases.size(), phone.sent);
    for (std::size_t i = 0; i < phone.releases.size(); ++i) {
        if (i > 0) { EXPECT_GT(phone.releases[i].stamp, phone.releases[i - 1].stamp) << i; }
        // Once the first bunch's lead is gone (it started the mapping late), pacing
        // only takes time off the hold (1 ms: the replay's step).
        EXPECT_LE(phone.releases[i].at, arrival.releases[i].at
                  + (i < 30 ? aa::wired_receiver::VideoContentClock::kMaxLeadNs : 1'000'000)) << i;
    }
    EXPECT_EQ(phone.late_releases, 0U);
    EXPECT_EQ(phone.capped, 0U);
    EXPECT_EQ(phone.pacing->resets, 0U);
    EXPECT_LT(phone.missed_slots, phone.sent / 100);
    EXPECT_GT(before.gap_p99, 100'000);
    EXPECT_GT(before.unpainted, before.frames / 20);
    EXPECT_LE(after.gap_p99, 50'000);
    EXPECT_LE(after.unpainted, after.frames / 200);
    // The signed contract's limits, on truthful pairs.
    EXPECT_GT(after.pairs, after.frames * 9 / 10);
    EXPECT_LE(std::max(std::abs(after.skew_p1), std::abs(after.skew_p99)), 50'000);
    EXPECT_LE(std::max(std::abs(after.skew_min), std::abs(after.skew_max)), 90'000);
    EXPECT_LE(std::abs(after.skew_p50 - before.skew_p50), 3'000);
    // The audio is the same audio at the same times.
    ASSERT_EQ(phone.completions.size(), arrival.completions.size());
    for (std::size_t i = 0; i < phone.completions.size(); ++i) {
        ASSERT_EQ(phone.completions[i].scheduled, arrival.completions[i].scheduled) << i;
        ASSERT_EQ(phone.completions[i].playout_offset, arrival.completions[i].playout_offset) << i;
    }
    EXPECT_TRUE(phone.pcm == arrival.pcm);
    EXPECT_EQ(arrival.role_offset_ms, "null"); // not tracked with arrival pacing
}

// #256 review P1: audio delayed by the link and video not is invisible to the
// signed pairs (each role's clock has its own origin); av_role_offset_ms shows it.
TEST(WirelessAudioWorker, RoleOffsetShowsAnAudioOnlyLinkDelay) {
    const auto captured = replay_capture(true, {}, 1'200);
    const auto delayed = replay_capture(true, [](std::int64_t) { return std::optional{80'000'000L}; }, 1'200);
    ASSERT_FALSE(captured.failure);
    ASSERT_FALSE(delayed.failure);
    ASSERT_NE(captured.role_offset_ms, "null");
    ASSERT_NE(delayed.role_offset_ms, "null");
    EXPECT_NEAR(std::stod(captured.role_offset_ms), 35, 5);
    EXPECT_NEAR(std::stod(delayed.role_offset_ms), std::stod(captured.role_offset_ms) + 80, 2);
    const auto skew = summarize(delayed);
    EXPECT_LE(std::max(std::abs(skew.skew_p1), std::abs(skew.skew_p99)), 50'000);
}

// Over releases in [from, to) s of the replay, in ms: the signed pairs' mean,
// the logged offsets' mean and, independent of every stamp, the median of
// (video shown - audio heard) for equal phone timestamps. An audio chunk is
// written whole, in order, so the k-th write holds the k-th chunk; a frame
// whose phone time no chunk covers has no audio to compare with.
struct SameContent final {
    double pair_mean{}, pair_max{}, offset{}, skew{};
    std::size_t pairs{}, frames{}, offsets{}, nulls{};
};
[[nodiscard]] SameContent same_content(const PacedReplay& replay, double from, double to) {
    SameContent out;
    const auto seconds = [](std::int64_t ns) { return static_cast<double>(ns - 1'000'000'000) / 1e9; };
    std::vector<double> skews, offsets;
    double sum = 0;
    for (std::size_t i = 0; i < replay.releases.size(); ++i) {
        const auto& frame = replay.releases[i];
        if (seconds(frame.at) < from || seconds(frame.at) >= to) { continue; }
        const auto shown = frame.at + 9'000'000;
        const auto next = std::upper_bound(replay.completions.begin(), replay.completions.end(), frame.stamp,
            [](std::int64_t t, const audio::WriteCompletion& c) {
                return t < c.scheduled.count - c.playout_offset.count;
            });
        if (next != replay.completions.begin()
            && frame.stamp < (next - 1)->scheduled_end.count - (next - 1)->playout_end_offset.count) {
            const auto skew = static_cast<double>((shown - frame.stamp)
                - ((next - 1)->playout_offset.count + 2'000'000)) / 1e6;
            sum += skew;
            out.pair_max = std::max(out.pair_max, std::abs(skew));
            ++out.pairs;
        }
        if (frame.frame == 0 || frame.frame > replay.video_phone_us.size()) { continue; }
        const auto phone = replay.video_phone_us[frame.frame - 1];
        const auto chunk = std::upper_bound(replay.audio_phone_us.begin(), replay.audio_phone_us.end(), phone);
        if (chunk == replay.audio_phone_us.begin()) { continue; }
        const auto into_us = static_cast<std::int64_t>(phone - *(chunk - 1));
        if (into_us >= 42'667) { continue; }
        const auto k = static_cast<std::size_t>(chunk - replay.audio_phone_us.begin() - 1);
        if (k >= replay.completions.size()) { continue; }
        skews.push_back(static_cast<double>(shown - (replay.completions[k].scheduled.count + 2'000'000
                                                     + into_us * 1'000)) / 1e6);
    }
    for (const auto& [at, text] : replay.role_offsets) {
        if (seconds(at) < from || seconds(at) >= to) { continue; }
        if (text == "null") { ++out.nulls; } else { offsets.push_back(std::stod(text)); }
    }
    const auto median = [](std::vector<double>& v) {
        if (v.empty()) { return 0.0; }
        std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(v.size() / 2), v.end());
        return v[v.size() / 2];
    };
    out.frames = skews.size();
    out.offsets = offsets.size();
    out.pair_mean = out.pairs ? sum / static_cast<double>(out.pairs) : 0;
    out.offset = offsets.empty() ? 0 : std::accumulate(offsets.begin(), offsets.end(), 0.0)
        / static_cast<double>(offsets.size());
    out.skew = median(skews);
    return out;
}

// aa_av_same_content.evaluate's 5 s windows of the replay, from `from_s` on:
// the pairs' mean minus the logged offsets' mean, judged only when the window
// has 30 pairs and an offset, and neither one of its offsets nor the next one
// (whose interval covers the window's end) is null. Beside it the truth: the
// mean of (video shown - audio heard) of its frames for equal phone times.
struct SmokeWindow final {
    double start_s{};
    bool judged{};
    double estimate{}, truth{};
    std::size_t pairs{}, frames{};
};
[[nodiscard]] std::vector<SmokeWindow> smoke_windows(const PacedReplay& replay, double from_s, double to_s) {
    std::vector<SmokeWindow> out;
    const auto seconds = [](std::int64_t ns) { return static_cast<double>(ns - 1'000'000'000) / 1e9; };
    for (double lo = from_s; lo + 5 <= to_s; lo += 5) {
        SmokeWindow window{lo};
        double pair_sum = 0, truth_sum = 0;
        for (std::size_t i = 0; i < replay.releases.size(); ++i) {
            const auto& frame = replay.releases[i];
            if (seconds(frame.at) < lo || seconds(frame.at) >= lo + 5) { continue; }
            const auto shown = frame.at + 9'000'000;
            const auto next = std::upper_bound(replay.completions.begin(), replay.completions.end(), frame.stamp,
                [](std::int64_t t, const audio::WriteCompletion& c) {
                    return t < c.scheduled.count - c.playout_offset.count;
                });
            if (next != replay.completions.begin()
                && frame.stamp < (next - 1)->scheduled_end.count - (next - 1)->playout_end_offset.count) {
                pair_sum += static_cast<double>((shown - frame.stamp)
                    - ((next - 1)->playout_offset.count + 2'000'000)) / 1e6;
                ++window.pairs;
            }
            if (frame.frame == 0 || frame.frame > replay.video_phone_us.size()) { continue; }
            const auto phone = replay.video_phone_us[frame.frame - 1];
            const auto chunk = std::upper_bound(replay.audio_phone_us.begin(), replay.audio_phone_us.end(), phone);
            if (chunk == replay.audio_phone_us.begin()) { continue; }
            const auto into_us = static_cast<std::int64_t>(phone - *(chunk - 1));
            const auto k = static_cast<std::size_t>(chunk - replay.audio_phone_us.begin() - 1);
            if (into_us >= 42'667 || k >= replay.completions.size()) { continue; }
            truth_sum += static_cast<double>(shown - (replay.completions[k].scheduled.count + 2'000'000
                                                      + into_us * 1'000)) / 1e6;
            ++window.frames;
        }
        double offset_sum = 0;
        std::size_t offsets = 0;
        bool withheld = false, covered = false;
        for (const auto& [at, text] : replay.role_offsets) {
            if (seconds(at) < lo) { continue; }
            withheld = withheld || text == "null";
            if (seconds(at) >= lo + 5) { covered = true; break; }
            offset_sum += text == "null" ? 0 : std::stod(text);
            offsets += text == "null" ? 0U : 1U;
        }
        window.judged = window.pairs >= 30 && offsets > 0 && !withheld && covered;
        if (window.judged) {
            window.estimate = pair_sum / static_cast<double>(window.pairs) - offset_sum / static_cast<double>(offsets);
        }
        window.truth = window.frames ? truth_sum / static_cast<double>(window.frames) : 0;
        out.push_back(window);
    }
    return out;
}

// Every judged window's estimate is the truth within `tolerance_ms`; returns
// how many were judged.
std::size_t expect_windows_true(const std::vector<SmokeWindow>& windows, double tolerance_ms) {
    std::size_t judged = 0;
    for (const auto& w : windows) {
        std::cout << "  window " << w.start_s << " s: " << (w.judged ? "judged" : "withheld") << " estimate "
                  << w.estimate << " truth " << w.truth << " (pairs " << w.pairs << ", frames " << w.frames
                  << ")\n";
        if (!w.judged) { continue; }
        ++judged;
        EXPECT_GE(w.frames, 30U) << w.start_s;
        EXPECT_NEAR(w.estimate, w.truth, tolerance_ms) << w.start_s;
    }
    return judged;
}

std::ostream& operator<<(std::ostream& out, const SameContent& s) {
    return out << "pairs " << s.pairs << " mean " << s.pair_mean << " max " << s.pair_max << ", offset " << s.offset
               << " (" << s.offsets << ", null " << s.nulls << "), same phone time " << s.skew << " over " << s.frames;
}

// #256 review: audio's link alone becomes 100 ms slower for 25 s and then
// recovers. Equal phone times end up 100 ms further apart and the signed pairs
// do not move; av_role_offset_ms does, and pair mean - offset (the smoke's
// av_same_content) is the skew measured at equal phone times, throughout.
TEST(WirelessAudioWorker, OneRoleDelayChangeMovesTheRoleOffsetAndNotThePairs) {
    const auto replay = replay_capture(true, [](std::int64_t at) {
        return std::optional<std::int64_t>{at >= 25'000'000'000 && at < 50'000'000'000 ? 100'000'000 : 0};
    });
    ASSERT_FALSE(replay.failure) << aa::to_string(*replay.failure);
    ASSERT_EQ(replay.releases.size(), replay.video_phone_us.size());
    ASSERT_EQ(replay.completions.size(), replay.audio_phone_us.size()); // one write a chunk
    const auto before = same_content(replay, 12, 25);
    const auto during = same_content(replay, 35, 50);
    const auto after = same_content(replay, 60, 74);
    std::cout << "before: " << before << "\nduring: " << during << "\nafter:  " << after << '\n';
    for (const auto* part : {&before, &during, &after}) {
        EXPECT_GT(part->pairs, 100U);
        EXPECT_GT(part->frames, 100U);
        EXPECT_GE(part->offsets, 5U);
        EXPECT_EQ(part->nulls, 0U);
        // The signed contract's limits hold in every part...
        EXPECT_LE(std::abs(part->pair_mean), 40);
        EXPECT_LE(part->pair_max, 90);
        // ...and the estimate is what is really shown against what is heard.
        EXPECT_NEAR(part->pair_mean - part->offset, part->skew, 3);
    }
    // And over the whole replay, the two steps included.
    const auto whole = summarize(replay);
    std::cout << "whole:  " << whole << '\n';
    EXPECT_LE(std::max(std::abs(whole.skew_p1), std::abs(whole.skew_p99)), 50'000);
    EXPECT_LE(std::max(std::abs(whole.skew_min), std::abs(whole.skew_max)), 90'000);
    EXPECT_NEAR(during.pair_mean, before.pair_mean, 3);
    EXPECT_NEAR(during.offset - before.offset, 100, 5);
    EXPECT_NEAR(after.offset, before.offset, 5);
    EXPECT_LE(std::abs(before.pair_mean - before.offset), 40); // av_same_content: pass, FAIL, pass
    EXPECT_GT(std::abs(during.pair_mean - during.offset), 80);
    EXPECT_LE(std::abs(after.pair_mean - after.offset), 40);
}

// One role starts over: audio pauses for 6 s and comes back. No offset is
// reported while there is none, nor for the interval it restarts in; then it
// is the same again.
TEST(WirelessAudioWorker, OneRoleResetIsReportedAsNullAndTheRoleOffsetRecovers) {
    const auto replay = replay_capture(true, [](std::int64_t at) {
        return at >= 25'000'000'000 && at < 31'000'000'000 ? std::nullopt : std::optional<std::int64_t>{0};
    });
    ASSERT_FALSE(replay.failure) << aa::to_string(*replay.failure);
    const auto before = same_content(replay, 12, 25);
    const auto silent = same_content(replay, 26.5, 31); // what had arrived plays until ~25.3 s
    const auto after = same_content(replay, 34, 74);
    std::cout << "before: " << before << "\nsilent: " << silent << "\nafter:  " << after << '\n';
    EXPECT_EQ(silent.offsets, 0U);
    EXPECT_GE(silent.nulls, 4U);
    EXPECT_EQ(after.nulls, 0U);
    EXPECT_GE(after.offsets, 20U);
    EXPECT_NEAR(after.offset, before.offset, 5);
    EXPECT_LE(after.pair_max, 90);
    ASSERT_EQ(replay.completions.size(), replay.audio_phone_us.size());
    EXPECT_NEAR(after.pair_mean - after.offset, after.skew, 3);
    ASSERT_EQ(replay.completions.size(), replay.audio_phone_us.size());
    std::cout << "smoke windows:\n";
    EXPECT_GE(expect_windows_true(smoke_windows(replay, 10, 75), 3), 10U);
}

// #256 review P2: a video-only step. Video's link alone is 100 ms slower from
// 25 s to 50 s, and its content clock (an envelope that slews) follows it. Every
// 5 s window the smoke judges, those with the transitions included, is the
// skew at equal phone times.
TEST(WirelessAudioWorker, VideoOnlyStepKeepsEveryJudgedWindowTrue) {
    const auto replay = replay_capture(true, {}, std::size(kA26WifiCapture), [](std::int64_t at, std::uint64_t) {
        return VideoHop{true, at >= 25'000'000'000 && at < 50'000'000'000 ? 100'000'000 : 0};
    });
    ASSERT_FALSE(replay.failure) << aa::to_string(*replay.failure);
    ASSERT_EQ(replay.releases.size(), replay.video_phone_us.size());
    ASSERT_EQ(replay.completions.size(), replay.audio_phone_us.size());
    std::cout << "video step, pacing resets " << replay.pacing->resets << ":\n";
    const auto windows = smoke_windows(replay, 10, 70); // the last has no record after it
    // Over 80 % of them judged, and every one true.
    EXPECT_GE(expect_windows_true(windows, 3) * 10, windows.size() * 8);
}

// #411 review round 2, through the production hold (configure_video_hold):
// video held 500 ms (frames from 25.1 s to 25.3 s arrive together at 25.6 s)
// is past its audio slot + 80 ms. With audio playing it is cut off (and, with
// no self-configuring key in this replay, video stays dark). In a 600 ms media
// audio gap the hold's delay is only extrapolated (playout_offset_at decays the
// last write's offset for a second), but no playout write holds that content:
// there is no audio slot to miss, and every frame is shown.
TEST(WirelessAudioWorker, LateVideoIsCutOffOnlyAgainstScheduledAudio) {
    const auto video = [](std::int64_t at, std::uint64_t) {
        VideoHop hop;
        if (at >= 25'100'000'000 && at < 25'600'000'000) { hop.late = 25'600'000'000 - at; }
        return hop;
    };
    const auto gap = [](std::int64_t at) {
        return at >= 25'000'000'000 && at < 25'600'000'000 ? std::nullopt : std::optional<std::int64_t>{0};
    };
    const auto rows = std::size(kA26WifiCapture) / 2; // ~37 s
    const auto playing = replay_capture(true, {}, rows, video);
    const auto paused = replay_capture(true, gap, rows, video);
    ASSERT_FALSE(playing.failure) << aa::to_string(*playing.failure);
    ASSERT_FALSE(paused.failure) << aa::to_string(*paused.failure);
    std::cout << "playing: shown " << playing.releases.size() << " of " << playing.sent
              << "; paused: shown " << paused.releases.size() << " of " << paused.sent << '\n';
    EXPECT_LT(playing.releases.size() + 100, playing.sent);
    EXPECT_EQ(paused.releases.size(), paused.sent);
}

// #411 review round 3: with a fixed video hold (--video-delay-ms 40, well
// under where this replay's audio really plays) the cutoff is still judged
// against the covered audio slot, not the hold. Frames held up to 170 ms are
// inside that slot + 80 ms and are all shown; judged against the 40 ms hold
// (120 ms), most of them would be cut off and video would stay dark.
TEST(WirelessAudioWorker, FixedHoldCutoffIsJudgedAgainstTheAudioSlot) {
    const auto video = [](std::int64_t at, std::uint64_t) {
        VideoHop hop;
        if (at >= 25'100'000'000 && at < 25'270'000'000) { hop.late = 25'270'000'000 - at; }
        return hop;
    };
    const auto rows = std::size(kA26WifiCapture) / 2; // ~37 s
    const auto replay = replay_capture(true, {}, rows, video, {}, 40);
    ASSERT_FALSE(replay.failure) << aa::to_string(*replay.failure);
    ASSERT_FALSE(replay.completions.empty());
    // The slot really is far from the hold.
    EXPECT_GT(replay.completions.back().playout_offset.count, 100'000'000);
    std::cout << "fixed 40 ms hold, audio offset " << replay.completions.back().playout_offset.count / 1'000'000
              << " ms: shown " << replay.releases.size() << " of " << replay.sent << '\n';
    EXPECT_EQ(replay.releases.size(), replay.sent);
}

// The phone's audio times are its own: a step of 2^60 us (2^63 ns modulo 2^64, so
// two of them overflow a signed sum; run it under UBSan) is withheld and played
// like any other audio.
TEST(WirelessAudioWorker, AnExtremeAudioTimestampStepIsWithheldAndPlays) {
    const auto plain = replay_capture(true, {}, 1'600);
    const auto replay = replay_capture(true, {}, 1'600, {}, [](std::int64_t at, std::uint64_t phone_us) {
        // Steps there, and back 2 s later.
        return phone_us + (at >= 12'000'000'000 && at < 14'000'000'000 ? std::uint64_t{1} << 60 : 0);
    });
    ASSERT_FALSE(replay.failure) << aa::to_string(*replay.failure);
    EXPECT_TRUE(replay.pcm == plain.pcm);
    ASSERT_EQ(replay.completions.size(), plain.completions.size());
    const auto stepped = same_content(replay, 11.5, 15.5);
    EXPECT_GE(stepped.nulls, 2U);
    const auto before = same_content(replay, 6, 11.5);
    const auto after = same_content(replay, 16, 20);
    EXPECT_GE(after.offsets, 2U);
    EXPECT_EQ(after.nulls, 0U);
    EXPECT_NEAR(after.offset, before.offset, 5);
}

TEST(WirelessAudioWorker, VideoClockStepsFenceTheOffsetWithoutChangingPcm) {
    const auto plain = replay_capture(true, {}, 2'000);
    const auto stepped = replay_capture(true, {}, 2'000, [](std::int64_t at, std::uint64_t phone) {
        VideoHop hop;
        if (at >= 12'000'000'000 && at < 18'000'000'000) { hop.phone_us = phone + 350'000; }
        return hop;
    });
    ASSERT_FALSE(plain.failure);
    ASSERT_FALSE(stepped.failure);
    EXPECT_EQ(stepped.pcm, plain.pcm);
    ASSERT_EQ(stepped.completions.size(), plain.completions.size());
    for (std::size_t i = 0; i < plain.completions.size(); ++i) {
        EXPECT_EQ(stepped.completions[i].scheduled, plain.completions[i].scheduled) << i;
        EXPECT_EQ(stepped.completions[i].playout_offset, plain.completions[i].playout_offset) << i;
    }
    const auto during = same_content(stepped, 13, 18);
    EXPECT_EQ(during.offsets, 0U);
    EXPECT_GE(during.nulls, 4U);
    const auto before = same_content(stepped, 7, 12);
    const auto recovered = same_content(stepped, 21, 25);
    EXPECT_GE(before.offsets, 3U);
    EXPECT_GE(recovered.offsets, 3U);
    EXPECT_NEAR(recovered.offset, before.offset, 5);
}

// #256 review P2: video-only re-anchors. A 6 s video gap that ends in a
// late-first-frame burst, then a frame without a phone time, a repeated one,
// one 200 ms back, and a new video session. Each window is either withheld or
// the skew at equal phone times.
//
// #259: the burst's frames come 400 ms after their phone times, after their
// audio has played. They and the bare (not self-configuring) slices behind
// them are dropped until the phone's fresh SPS + PPS + IDR, its answer to the
// late-video IDR request (this replay has no request hook, so it comes on a
// schedule, at 26.6 s). Every other frame is shown.
TEST(WirelessAudioWorker, VideoOnlyReanchorsAreWithheldOrTrue) {
    constexpr std::int64_t kResume = 26'000'000'000;
    constexpr std::int64_t kFreshKeyAt = 26'600'000'000;
    std::uint64_t previous = 0;
    std::array<bool, 5> done{};
    std::size_t before_gap = 0, skipped = 0, after_key = 0;
    const auto replay = replay_capture(true, {}, std::size(kA26WifiCapture),
                                       [&](std::int64_t at, std::uint64_t phone) {
        VideoHop hop;
        hop.arrives = at < 20'000'000'000 || at >= kResume;
        if (at >= kResume && at < 26'400'000'000) { hop.late = 26'400'000'000 - at; }
        // The first frame from `when` on.
        const auto once = [&](std::size_t event, std::int64_t when) {
            return at >= when && !std::exchange(done[event], true);
        };
        hop.fresh_key = once(4, kFreshKeyAt);
        if (once(0, 36'000'000'000)) { hop.phone_us = 0; }
        if (once(1, 46'000'000'000)) { hop.phone_us = previous; }
        if (once(2, 56'000'000'000)) { hop.phone_us = phone - 200'000; }
        hop.new_session = once(3, 66'000'000'000);
        previous = phone;
        if (hop.arrives) { ++(at < kResume ? before_gap : at < kFreshKeyAt ? skipped : after_key); }
        return hop;
    });
    ASSERT_FALSE(replay.failure) << aa::to_string(*replay.failure);
    ASSERT_EQ(replay.video_phone_us.size(), before_gap + skipped + after_key);
    ASSERT_GT(skipped, 10U);
    // Frame ids are 1-based ingress order: exactly the frames from the late
    // burst up to the fresh key are missing, each other frame shown once.
    ASSERT_EQ(replay.releases.size(), before_gap + after_key);
    for (std::size_t i = 0; i < replay.releases.size(); ++i) {
        const auto expected = i < before_gap ? i + 1 : i + 1 + skipped;
        ASSERT_EQ(replay.releases[i].frame, expected) << i;
    }
    ASSERT_EQ(replay.completions.size(), replay.audio_phone_us.size());
    std::cout << "video re-anchors, pacing resets " << replay.pacing->resets << ":\n";
    // Records come every 30 released frames; with the skipped ones the last
    // comes before 75 s, so the 70 s window has no record after it.
    const auto windows = smoke_windows(replay, 10, 70);
    expect_windows_true(windows, 3);
    EXPECT_GE(replay.pacing->resets, 5U);
    // Each re-anchor withholds its window and no other; the gap's: the one
    // before it too (the next record, after the gap, covers its end), the one
    // without frames and the one the burst restarts in.
    for (const double withheld : {15.0, 20.0, 25.0, 35.0, 45.0, 55.0, 65.0}) {
        const auto w = std::find_if(windows.begin(), windows.end(), [&](const SmokeWindow& x) {
            return x.start_s == withheld;
        });
        ASSERT_NE(w, windows.end());
        EXPECT_FALSE(w->judged) << withheld;
    }
    for (const double judged : {10.0, 30.0, 40.0, 50.0, 60.0}) {
        const auto w = std::find_if(windows.begin(), windows.end(), [&](const SmokeWindow& x) {
            return x.start_s == judged;
        });
        ASSERT_NE(w, windows.end());
        EXPECT_TRUE(w->judged) << judged;
    }
}


// Neon P1 #1 (round 4): across an output gap (an underrun's skip and refill)
// the router may lower the offset by half the output gap at once. The video
// lookup returned the old offset flat across the gap, so frames arriving in it
// were held for it and the down-slew floor kept the first frames after the
// resume up to ~160 ms too long. It now draws the router's own line across the
// gap (slope >= -1/3 of content time, which is what half the output gap is:
// d <= og/2 with cg = og + d).
TEST(WirelessAudioWorker, PlayoutOffsetLookupFollowsTheRouterAcrossGaps) {
    const auto replay = replay_through_worker(16, [](std::int64_t second) {
        return second == 10 ? std::int64_t{800} : std::int64_t{20};
    }, 3);
    ASSERT_FALSE(replay.failure) << aa::to_string(*replay.failure);
    ASSERT_GE(replay.stats.playout_underruns, 1U);
    ASSERT_FALSE(replay.gaps.empty());
    bool fell = false;
    for (const auto& gap : replay.gaps) {
        EXPECT_NEAR(static_cast<double>(gap.lookup), static_cast<double>(gap.expected), 1e6);
        EXPECT_GE(gap.slope_milli, -334);
        fell = fell || gap.slope_milli < 0;
    }
    EXPECT_TRUE(fell) << "no gap lowered the offset";
}

// While a gap is still open the lookup predicts the router's own clamp: half
// the output gap, a third of the content gap, toward the depth (round 6, Neon
// P2-1: the round-5 1/2 misread the clamp's output-clock times as content
// times and released frames in an open gap up to ~90 ms early).
TEST(WirelessAudioWorker, PlayoutOffsetLookupInAnOpenGapFallsByAThirdOfTheContentGap) {
    const auto replay = replay_through_worker(8, [](std::int64_t) { return std::int64_t{20}; }, 4);
    ASSERT_FALSE(replay.failure) << aa::to_string(*replay.failure);
    const auto [lookup, end_offset] = replay.open_gap;
    ASSERT_GT(end_offset, 170'000'000) << "grouped delivery should hold the offset above depth + 50 ms";
    EXPECT_NEAR(static_cast<double>(lookup), static_cast<double>(end_offset - 100'000'000 / 3), 1e6);
}

// Neon P1-1 (round 5): a pause without a stop message leaves the history in
// place and the resume anchors at the depth. Interpolating across a 120 s
// recorded gap multiplied ~-130 ms by ~120 s in int64 (UB; wrapped to a
// ~270 ms hold here). Past a second the lookup now falls back to the depth.
TEST(WirelessAudioWorker, PlayoutOffsetLookupAcrossALongPauseFallsBackToTheDepth) {
    const auto replay = replay_through_worker(128, [](std::int64_t second) {
        return second == 5 ? std::int64_t{240'000} : std::int64_t{20};
    }, 4);
    ASSERT_FALSE(replay.failure) << aa::to_string(*replay.failure);
    ASSERT_EQ(replay.pauses.size(), 1U);
    const auto [lookup, before] = replay.pauses.front();
    EXPECT_GT(before, 200'000'000) << "the grouped phone should hold the offset well above the depth";
    EXPECT_EQ(lookup, 0) << "fallback (the caller holds the depth)";
}

// Neon P2 #4 (round 4): the history the video hold reads is dropped exactly
// when no stream plays on the playout clock any more (as the router drops its
// own slew state), not by channel: a guidance stream playing alone and
// stopping leaves no stale offset, and media stopping while guidance plays
// keeps guidance's.
TEST(WirelessAudioWorker, PlayoutHistoryClearsWhenNoStreamIsAnchored) {
    auto gate = std::make_shared<SinkGate>();
    audio::AudioRenderWorker audio{quiet_drift_rules_config(), {}, fake_router(gate)};
    ASSERT_TRUE(audio.ready());
    const auto guidance = proto::ChannelRole::guidance_audio;
    const auto media = proto::ChannelRole::media_audio;
    const std::vector<std::byte> voice(6400, std::byte{0x10});
    const aa::core::Nanoseconds t0{1'000'000'000};
    ASSERT_TRUE(audio.submit({{guidance, 1, t0}, voice}, {guidance, 0, 1, 1}));
    ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
    EXPECT_GT(audio.playout_offset_at(t0).count(), 0);
    audio.invalidate(guidance, 1); // guidance alone stops
    EXPECT_EQ(audio.playout_offset_at(t0).count(), 0);

    const aa::core::Nanoseconds t1{3'000'000'000};
    ASSERT_TRUE(audio.submit({{guidance, 2, t1}, voice}, {guidance, 1, 2, 1}));
    ASSERT_TRUE(audio.submit({{media, 3, t1}, pcm_chunk_2048()}, {media, 0, 3, 1}));
    ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
    ASSERT_GT(audio.playout_offset_at(t1).count(), 0);
    audio.invalidate(media, 1); // media stops; guidance still plays
    EXPECT_GT(audio.playout_offset_at(t1).count(), 0);
    audio.stop();
    EXPECT_TRUE(audio.finish());
}

// Neon P1-2 (round 5): a sink write in flight when the last stream is
// cancelled completed afterwards and pushed the cancelled stream's offset back
// into the history invalidate() had just cleared (and re-seeded the router's
// slew). A write completing with no stream anchored now records nothing.
TEST(WirelessAudioWorker, PlayoutWriteCompletingAfterTheLastStreamStopsLeavesNoHistory) {
    auto gate = std::make_shared<SinkGate>();
    gate->block_write_index = 1;
    audio::AudioRenderWorker audio{quiet_drift_rules_config(), {}, fake_router(gate)};
    ASSERT_TRUE(audio.ready());
    const auto guidance = proto::ChannelRole::guidance_audio;
    const std::vector<std::byte> voice(6400, std::byte{0x10});
    const aa::core::Nanoseconds t0{1'000'000'000};
    ASSERT_TRUE(audio.submit({{guidance, 1, t0}, voice}, {guidance, 0, 1, 1}));
    ASSERT_TRUE(gate->wait_entered(1));
    audio.invalidate(guidance, 1); // the stream stops mid-write
    EXPECT_EQ(audio.playout_offset_at(t0).count(), 0);
    gate->release();
    ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
    {
        std::unique_lock lock(gate->mutex);
        ASSERT_TRUE(gate->cv.wait_for(lock, std::chrono::seconds{2}, [&] { return gate->writes_completed >= 1U; }));
    }
    EXPECT_EQ(audio.playout_offset_at(t0).count(), 0) << "the stale write repopulated the history";
    audio.stop();
    EXPECT_TRUE(audio.finish());
}

TEST(WirelessAudioWorker, PlayoutWriteCompletesWhenCancelledRoleHasAnAnchoredPeer) {
    using namespace std::chrono_literals;
    auto gate = std::make_shared<SinkGate>();
    gate->block_write_index = 2;
    audio::AudioRenderWorker audio{quiet_drift_rules_config(), {}, fake_router(gate)};
    ASSERT_TRUE(audio.ready());
    const auto media = proto::ChannelRole::media_audio;
    const auto guidance = proto::ChannelRole::guidance_audio;
    const aa::core::Nanoseconds first{1'000'000'000};
    ASSERT_TRUE(audio.submit({{media, 1, first}, pcm_chunk_2048()}, {media, 0, 1, 1}));
    ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + 2s));
    ASSERT_GT(audio.playout_offset_at(first).count(), 0);

    const std::vector<std::byte> voice(6400, std::byte{0x10});
    const aa::core::Nanoseconds overlay{first.count + kChunkNs};
    ASSERT_TRUE(audio.submit({{guidance, 2, overlay}, voice}, {guidance, 0, 2, 1}));
    ASSERT_TRUE(gate->wait_entered(2));
    audio.invalidate(guidance, 1);
    EXPECT_GT(audio.playout_offset_at(first).count(), 0);
    gate->release();
    ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + 2s));
    EXPECT_EQ(gate->writes_completed, 2U);
    EXPECT_GT(audio.playout_offset_at(overlay).count(), 0);
    audio.invalidate(media, 1);
    EXPECT_EQ(audio.playout_offset_at(overlay).count(), 0);
    EXPECT_TRUE(audio.finish());
}

// #266: the collector places a record read after its window by this stamp alone.
TEST(WirelessAudioWorker, NonBlockingRecordsCarryTheirEmissionTime) {
    const auto now = [] {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(
                   std::chrono::steady_clock::now().time_since_epoch()).count();
    };
    const auto before = now();
    StdoutCapture capture;
    wr::log_media("media_timing", "{\"event\":\"media_timing\"}");
    wr::log_line_nonblocking("{\"event\":\"decode_stats\",\"frame_drops\":0}");
    const auto output = capture.stop();
    const auto after = now();
    const std::regex stamped{
        R"(\{"event":"media_timing","emit_ns":([0-9]+)\}\n\{"event":"decode_stats","frame_drops":0,"emit_ns":([0-9]+)\}\n)"};
    std::smatch match;
    ASSERT_TRUE(std::regex_match(output, match, stamped)) << output;
    EXPECT_LE(before, std::stoll(match[1].str()));
    EXPECT_LE(std::stoll(match[1].str()), std::stoll(match[2].str()));
    EXPECT_LE(std::stoll(match[2].str()), after);
}

} // namespace
