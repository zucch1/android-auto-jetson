// SPDX-License-Identifier: GPL-3.0-or-later
#include "../../tools/ScreenGate.hpp"
#include "../../tools/aa-test-receiver/annexb_units.hpp"
#include "harness.hpp"
#include "../session/Fakes.hpp"
#include "../video_socket/large_au_fixture.hpp"
#include "../video_socket/pair.hpp"
#include <aa/consumer/Decode.hpp>
#include <gtest/gtest.h>

namespace {
namespace p = aa::protocol;
namespace tr = aa::transport;
using aa::core::Milliseconds;
using aa::wired_receiver::VideoOutlet;

class ScreenGateReplay : public testing::TestWithParam<aa::session::LinkKind> {};

TEST_P(ScreenGateReplay, TenReturnsKeepPcmAndDecodeOnlyFreshPictures) {
    using namespace std::chrono_literals;
    const auto fixture = aatestreceiver::parse_annexb_units(
        aa::videotest::load_media_fixture("h264_720p30_baseline_90f.h264"));
    ASSERT_EQ(fixture.size(), 90U);
    ASSERT_TRUE(fixture[0].idr);
    ASSERT_TRUE(aa::wired_receiver::carries_decoder_start(fixture[0].data, p::VideoCodec::h264));
    ASSERT_FALSE(fixture[1].idr);

    aa::session::test::MapTrustStore trust;
    const aa::trust::PhoneIdentity phone{"screen-gate-replay"};
    trust.set(phone, aa::trust::Decision::approved);
    aa::session::test::ManualClock clock;
    wiredtest::CaptureSink capture;
    aa::diagnostics::Diagnostics diagnostics{capture};
    wiredtest::ScriptedTransport transport;
    wiredtest::RecordingSink audio;
    std::vector<std::string> logs;
    VideoOutlet outlet{[&](const std::string& line) { logs.push_back(line); }};
    aa::app::WiredSessionConfig config;
    config.lifecycle.link = GetParam();
    if (GetParam() == aa::session::LinkKind::wireless)
        config.on_video_start = [&] { return outlet.request_startup_idr(); };
    aa::app::WiredSession session{{trust, clock, diagnostics}, config};
    outlet.set_idr_recovery({
        [&] { return session.video_projecting(); },
        [&] { return session.request_video_idr(); },
        [&] { return std::chrono::steady_clock::time_point{std::chrono::nanoseconds{clock.now().count}}; },
    });
    ASSERT_TRUE(session.configure(wiredtest::golden_services()));
    ASSERT_TRUE(session.register_av_sink(p::ChannelRole::video, outlet));
    ASSERT_TRUE(session.register_av_sink(p::ChannelRole::media_audio, audio));
    session.attach_transport(&transport);
    auto owned = std::make_unique<wiredtest::FakeHandshakeCipher>();
    auto* cipher = owned.get();
    session.attach_cipher(std::move(owned));
    ASSERT_TRUE(session.apply(aa::session::Event::start_discovery));
    ASSERT_TRUE(session.phone_discovered(phone));
    ASSERT_TRUE(session.apply(aa::session::Event::transport_ready));
    wiredtest::walk_auth(session, transport);
    ASSERT_TRUE(session.authenticated());
    ASSERT_TRUE(session.announce_services());
    const auto receive = [&](std::uint8_t channel, std::vector<std::byte> payload) {
        auto frames = tr::encode_message({channel, tr::MessageKind::specific, std::move(payload)},
                                         tr::Encryption::encrypted, cipher);
        ASSERT_TRUE(frames);
        for (auto& frame : frames.value()) { transport.push_inbound(std::move(frame)); }
        ASSERT_TRUE(session.poll_transport());
    };

    aa::tools::ScreenGate gate;
    aa::tools::ScreenInputQueue input;
    std::uint64_t dropped{};
    const auto apply = [&](std::uint64_t generation) {
        return gate.service(generation, session, outlet, [&](bool enabled) { dropped = input.set_visible(enabled); });
    };
    const auto focus = [&](p::VideoFocusMode mode, bool unsolicited) {
        const auto frame = tr::decode_frame(transport.last_sent());
        ASSERT_TRUE(frame);
        const auto opened = cipher->open(frame.value().payload);
        ASSERT_TRUE(opened);
        EXPECT_EQ(opened.value(), p::encode(p::VideoFocusNotification{mode, unsolicited}).value());
    };
    // Start without a consumer and verify setup does not override native focus.
    ASSERT_TRUE(apply(3));
    ASSERT_NO_FATAL_FAILURE(receive(99, p::encode(p::AvSinkSetup{p::AvSinkCodec::h264}).value()));
    focus(p::VideoFocusMode::native, true);
    ASSERT_NO_FATAL_FAILURE(receive(99, p::encode(p::AvSinkStart{-7, 0}).value()));
    ASSERT_NO_FATAL_FAILURE(receive(100, p::encode(p::AvSinkSetup{p::AvSinkCodec::pcm}).value()));
    ASSERT_NO_FATAL_FAILURE(receive(100, p::encode(p::AvSinkStart{8, 0}).value()));
    ASSERT_TRUE(session.apply(aa::session::Event::negotiation_succeeded));

    const auto opens = session.channel_opens();
    const auto auth = session.auth_completes();
    auto pair = videotest::make_pair({});
    ASSERT_TRUE(pair);
    outlet.install(std::move(pair.value().producer));
    const auto picture = [&](std::size_t index) {
        std::vector<std::byte> payload(10);
        for (auto byte : fixture[index].data) payload.push_back(static_cast<std::byte>(byte));
        receive(99, std::move(payload));
    };
    const auto empty = [&] {
        auto next = pair.value().consumer.receive(Milliseconds{0});
        ASSERT_FALSE(next);
        EXPECT_EQ(next.error().code(), aa::ErrorCode::timeout);
    };
    std::uint64_t last_frame{};
    std::vector<std::uint64_t> decoded;
    for (unsigned cycle = 0; cycle < 10; ++cycle) {
        SCOPED_TRACE(cycle);
        ASSERT_TRUE(apply(2 * cycle + 3));
        EXPECT_FALSE(gate.visible());
        input.push(aa::ipc::KeyEvent{66, true});
        EXPECT_FALSE(input.pop());
        EXPECT_FALSE(outlet.has_pending());
        EXPECT_FALSE(session.video_projecting());
        const auto before = transport.sent_count();
        EXPECT_FALSE(session.submit_input(aa::ipc::KeyEvent{66, true}));
        ASSERT_TRUE(outlet.service_pending());
        EXPECT_EQ(transport.sent_count(), before);
        receive(99, p::encode(p::VideoFocusRequest{p::VideoFocusMode::projected}).value());
        focus(p::VideoFocusMode::native, false);
        picture(0);
        empty();
        EXPECT_EQ(decoded.size(), cycle);
        std::vector<std::byte> pcm(14);
        pcm.back() = static_cast<std::byte>(cycle);
        receive(100, pcm);
        ASSERT_EQ(audio.payloads.size(), cycle + 1);
        EXPECT_EQ(audio.payloads.back().back(), pcm.back());

        const auto hidden = transport.sent_count();
        ASSERT_TRUE(apply(2 * cycle + 4));
        // Focus changes immediately. A rapid return can hit the 250 ms
        // nudge limit, but a silent phone must still get the retry on time.
        ASSERT_GE(transport.sent_count(), hidden + 1);
        focus(p::VideoFocusMode::projected, true);
        clock.set({static_cast<std::int64_t>(cycle) * 250'000'000});
        ASSERT_TRUE(outlet.service_pending());
        EXPECT_EQ(transport.sent_count(), hidden + 2);
        focus(p::VideoFocusMode::projected, true);
        EXPECT_TRUE(gate.visible());
        EXPECT_EQ(dropped, 2 * cycle + 1);
        input.push(aa::ipc::KeyEvent{66, true});
        ASSERT_TRUE(session.submit_input(aa::ipc::KeyEvent{66, false}));
        outlet.set_presentation_delay(0ms);
        picture(1);
        empty();
        picture(0);
        auto& consumer = pair.value().consumer;
        const auto next = consumer.receive(Milliseconds{500});
        ASSERT_TRUE(next);
        ASSERT_EQ(next.value(), aa::ipc::ReceiveStatus::complete);
        const auto& unit = consumer.access_unit();
        ASSERT_TRUE(unit.idr);
        ASSERT_GT(unit.frame, last_frame);
        last_frame = unit.frame;
        aa::consumer::DecodeConfig decode{};
        decode.caps = {1280, 720, 30};
        decode.backend = aa::consumer::DecodeBackend::software;
        decode.on_frame = [&](const aa::consumer::DecodedFrame& frame) { decoded.push_back(frame.frame); };
        auto decoder = aa::consumer::DecodeHelper::open(std::move(decode));
        ASSERT_TRUE(decoder);
        ASSERT_TRUE(decoder.value().submit(unit));
        ASSERT_TRUE(decoder.value().end_of_stream());
        for (int i = 0; i < 100 && decoded.size() == cycle; ++i)
            ASSERT_TRUE(decoder.value().pump(Milliseconds{20}));
        ASSERT_EQ(decoded.size(), cycle + 1);
        EXPECT_EQ(decoded.back(), last_frame);
        EXPECT_EQ(session.state(), aa::session::State::active);
        EXPECT_EQ(session.auth_completes(), auth);
        EXPECT_EQ(session.channel_opens(), opens);
        outlet.set_presentation_delay(100ms);
        picture(0);
        ASSERT_TRUE(outlet.has_pending());
        ASSERT_TRUE(apply(2 * cycle + 5));
        focus(p::VideoFocusMode::native, true);
        EXPECT_EQ(dropped, 2 * cycle + 2);
        EXPECT_FALSE(input.pop());
        clock.set({static_cast<std::int64_t>(cycle) * 250'000'000 + 200'000'000});
        ASSERT_TRUE(outlet.service_pending());
        empty();
    }
    // Some phones stop the encoder while hidden. Show before the next
    // AV START and make sure only one owner begins startup recovery.
    receive(99, p::encode(p::AvSinkStop{}).value());
    ASSERT_TRUE(apply(24));
    const auto starts = [&] {
        return std::count(logs.begin(), logs.end(), R"({"event":"video_start"})");
    };
    const auto before_start = starts();
    receive(99, p::encode(p::AvSinkStart{-8, 0}).value());
    ASSERT_TRUE(apply(24));
    EXPECT_EQ(starts(), before_start + 1);
    // One pre-IDR delta and one held picture retired per cycle. Per-drop
    // diagnostics are rate limited, so check the final cumulative count.
    outlet.close();
    EXPECT_NE(std::find(logs.begin(), logs.end(), R"({"event":"decode_stats","frame_drops":20})"),
              logs.end());
}

TEST(ScreenGate, FirstShowKeepsAnAttachedPictureButCoalescedHideShowRetiresIt) {
    using namespace std::chrono_literals;
    aa::session::test::MapTrustStore trust;
    aa::session::test::ManualClock clock;
    wiredtest::CaptureSink capture;
    aa::diagnostics::Diagnostics diagnostics{capture};
    aa::app::WiredSession session{{trust, clock, diagnostics}};
    VideoOutlet outlet{[](const auto&) {}};
    ASSERT_TRUE(session.configure(wiredtest::golden_services()));
    ASSERT_TRUE(session.register_av_sink(p::ChannelRole::video, outlet));
    auto pair = videotest::make_pair({});
    ASSERT_TRUE(pair);
    outlet.install(std::move(pair.value().producer));
    outlet.set_presentation_delay(100ms);
    ASSERT_TRUE(outlet.on_message({{p::ChannelRole::video, 1, {1}}, wiredtest::kVideoIdr}));
    ASSERT_TRUE(outlet.has_pending());
    aa::tools::ScreenGate gate;
    std::vector<bool> input;
    const auto record = [&](bool enabled) { input.push_back(enabled); };
    ASSERT_TRUE(gate.service(2, session, outlet, record));
    EXPECT_TRUE(input.empty());
    EXPECT_TRUE(outlet.has_pending());
    ASSERT_TRUE(gate.service(4, session, outlet, record));
    EXPECT_EQ(input, (std::vector<bool>{false, true}));
    EXPECT_FALSE(outlet.has_pending());
}

TEST(ScreenGate, HideDuringOverflowFencesInFlightKeyframeAndDelayedArrival) {
    using namespace std::chrono_literals;
    for (const bool delayed : {false, true}) {
        SCOPED_TRACE(delayed);
        VideoOutlet outlet{[](const auto&) {}};
        auto pair = videotest::make_pair({});
        ASSERT_TRUE(pair);
        bool blocked = true;
        pair.value().producer.set_datagram_send_for_test(
            [&](int fd, const void* data, std::size_t size, int flags, int& error) -> std::ptrdiff_t {
                if (blocked) { error = EAGAIN; return -1; }
                return ::send(fd, data, size, flags);
            });
        outlet.install(std::move(pair.value().producer));
        auto now = std::chrono::steady_clock::time_point{10s};
        unsigned hides{};
        outlet.set_idr_recovery({
            [] { return true; },
            [&]() -> aa::core::Result<void> {
                ++hides;
                outlet.retire_screen();
                return {};
            },
            [&] { return now; },
        });
        const auto key = [&](std::uint64_t sequence) {
            return outlet.on_message({{p::ChannelRole::video, sequence, {1}}, wiredtest::kVideoIdr});
        };
        ASSERT_TRUE(key(1));
        ASSERT_EQ(outlet.pending_units(), 1U);
        if (delayed) {
            outlet.set_presentation_delay(10ms);
            ASSERT_TRUE(key(2));
            ASSERT_EQ(outlet.delayed_units(), 1U);
        }
        blocked = false;
        now += 2s;
        ASSERT_TRUE(key(3)); // draining the over-age AU dispatches the hide
        ASSERT_EQ(hides, 1U);
        EXPECT_FALSE(outlet.has_pending());
        now += 1s;
        ASSERT_TRUE(outlet.service_pending());
        const auto received = pair.value().consumer.receive(Milliseconds{0});
        ASSERT_FALSE(received);
        EXPECT_EQ(received.error().code(), aa::ErrorCode::timeout);
    }
}

INSTANTIATE_TEST_SUITE_P(BothTransports, ScreenGateReplay,
    testing::Values(aa::session::LinkKind::wired, aa::session::LinkKind::wireless));
} // namespace
