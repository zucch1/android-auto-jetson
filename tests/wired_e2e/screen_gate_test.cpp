// SPDX-License-Identifier: GPL-3.0-or-later
#include "../../tools/ScreenGate.hpp"
#include "../../tools/wireless-receiver/ManagedVideo.hpp"
#include "../../tools/aa-test-receiver/annexb_units.hpp"
#include "harness.hpp"
#include "../session/Fakes.hpp"
#include "../video_socket/large_au_fixture.hpp"
#include "../video_socket/pair.hpp"
#include <aa/consumer/Decode.hpp>
#include <aa/ipc/ControlService.hpp>
#include <aa/ipc/InputChannel.hpp>
#include <gtest/gtest.h>
#include <filesystem>
#include <thread>
#include <unistd.h>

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

namespace {

struct ManagedScreenTestCreds final : aa::ipc::PeerCredentialLookup {
    aa::ipc::BusName owner{":1.42"};
    aa::ipc::BusName name{"org.custom.Consumer"};
    aa::core::Result<std::uint32_t> unix_uid(const aa::ipc::BusName& caller) const override {
        if (caller == owner) return 1000U;
        return aa::Error{aa::ErrorCode::ipc_peer_unauthorized};
    }
    aa::core::Result<aa::ipc::BusName> name_owner(const aa::ipc::BusName& n) const override {
        if (n == name) return owner;
        return aa::Error{aa::ErrorCode::ipc_peer_unauthorized};
    }
};

struct ManagedScreenTestEvents final : aa::ipc::ControlEventSink {
    void emit(const aa::ipc::ControlEvent&) override {}
};

struct ManagedScreenTestIds final : aa::ipc::PairingIdSource {
    std::uint64_t next_id{1};
    aa::core::PairingRequestId next() override { return aa::core::PairingRequestId{next_id++}; }
};

struct ManagedScreenTestPhones final : aa::ipc::PhoneDirectory {
    aa::core::Result<void> forget(aa::core::PhoneId) override { return {}; }
    aa::core::Result<std::vector<std::map<std::string, std::string>>> list_phones() const override {
        return std::vector<std::map<std::string, std::string>>{
            {{"phone_id", "7"}, {"transport", "wired"}},
            {{"phone_id", "8"}, {"transport", "wireless"}}};
    }
    aa::core::Result<void> pairing_requested(aa::core::PairingRequestId) override { return {}; }
    aa::core::Result<aa::core::PhoneId> pairing_confirmed(aa::core::PairingRequestId) override {
        return aa::core::PhoneId{7};
    }
    void pairing_cancelled(aa::core::PairingRequestId) override {}
    std::vector<aa::core::PairingRequestId> reap_expired() override { return {}; }
    std::vector<aa::core::PairingRequestId> take_invalidated_pairings() override { return {}; }
};

struct ShortSocketDir final {
    std::filesystem::path dir;
    ShortSocketDir() {
        char tmpl[] = "/tmp/aa-sg-XXXXXX";
        if (::mkdtemp(tmpl) != nullptr) dir = tmpl;
    }
    ~ShortSocketDir() {
        std::error_code ec;
        if (!dir.empty()) std::filesystem::remove_all(dir, ec);
    }
};

aa::core::Result<aa::ipc::VideoConsumer> connect_ui_and_poll(
    const aa::ipc::VideoSocketPath& path,
    aa::ipc::VideoServer& server,
    aa::wireless_receiver::ManagedVideoBroker& broker) {
    aa::core::Result<aa::ipc::VideoConsumer> consumer = aa::Error{aa::ErrorCode::timeout};
    std::atomic<bool> done{false};
    std::thread client([&] {
        consumer = aa::ipc::connect_video_consumer(
            path, {{}, aa::ipc::current_uid(), Milliseconds{2000}});
        done.store(true);
    });
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds{3};
    while (!done.load() && std::chrono::steady_clock::now() < until) {
        (void)broker.poll(server);
        std::this_thread::sleep_for(std::chrono::milliseconds{2});
    }
    client.join();
    (void)broker.poll(server);
    return consumer;
}

void clear_screen_baselines(aa::ipc::ResourceGrantCore& core) {
    for (const auto kind : aa::ipc::kAllResources) {
        if (const auto fence = core.pending_retire_fence(kind)) {
            ASSERT_TRUE(core.report_baseline_clean(*fence).has_value());
        }
    }
}

} // namespace

TEST_P(ScreenGateReplay, ManagedKillUiTenTimesKeepsSessionAndAudioAndSerializesAttachments) {
    using namespace std::chrono_literals;
    const auto fixture = aatestreceiver::parse_annexb_units(
        aa::videotest::load_media_fixture("h264_720p30_baseline_90f.h264"));
    ASSERT_EQ(fixture.size(), 90U);

    ShortSocketDir sock_dir;
    ASSERT_FALSE(sock_dir.dir.empty());
    const aa::ipc::VideoSocketPath sock_path{(sock_dir.dir / "v.sock").string()};
    auto server_res = aa::ipc::VideoServer::listen(sock_path, {{}, aa::ipc::current_uid(), true});
    ASSERT_TRUE(server_res.has_value());
    auto& server = server_res.value();

    aa::wireless_receiver::ManagedVideoBroker broker;
    broker.set_serialized(true);

    ManagedScreenTestCreds creds;
    ManagedScreenTestEvents events;
    ManagedScreenTestIds ids;
    ManagedScreenTestPhones phones;
    aa::ipc::ControlService control{
        {1000, true, {aa::ipc::ResourceMode::managed, creds.name.value}, 101},
        {creds, events, ids, phones}};
    clear_screen_baselines(*control.resource_grants());
    ASSERT_TRUE(control.register_consumer(creds.owner, creds.name).has_value());
    ASSERT_TRUE(control.resume_grants(creds.owner, 101, 1).has_value());
    if (GetParam() == aa::session::LinkKind::wireless) {
        ASSERT_TRUE(control.grant_resource(creds.owner, 101, "wifi", 0, 0, {}).has_value());
        ASSERT_TRUE(control.grant_resource(creds.owner, 101, "bluetooth", 0, 0, {}).has_value());
        ASSERT_TRUE(control.start_session(creds.owner, 101, "wireless", {8}).has_value());
    } else {
        ASSERT_TRUE(control.start_session(creds.owner, 101, "wired", {7}).has_value());
    }
    const auto screen_grant = control.grant_resource(creds.owner, 101, "screen", 0, 0, {});
    ASSERT_TRUE(screen_grant.has_value());

    aa::session::test::MapTrustStore trust;
    const aa::trust::PhoneIdentity phone{"managed-kill-ui-10x"};
    trust.set(phone, aa::trust::Decision::approved);
    aa::session::test::ManualClock clock;
    wiredtest::CaptureSink capture;
    aa::diagnostics::Diagnostics diagnostics{capture};
    wiredtest::ScriptedTransport transport;
    wiredtest::RecordingSink audio;
    VideoOutlet outlet{[](const std::string&) {}};
    aa::app::WiredSessionConfig config;
    config.lifecycle.link = GetParam();
    if (GetParam() == aa::session::LinkKind::wireless) {
        config.on_video_start = [&] { return outlet.request_startup_idr(); };
    }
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
        for (auto& frame : frames.value()) transport.push_inbound(std::move(frame));
        ASSERT_TRUE(session.poll_transport());
    };
    const auto last_focus = [&](p::VideoFocusMode mode, bool unsolicited) {
        const auto frame = tr::decode_frame(transport.last_sent());
        ASSERT_TRUE(frame);
        const auto opened = cipher->open(frame.value().payload);
        ASSERT_TRUE(opened);
        EXPECT_EQ(opened.value(), p::encode(p::VideoFocusNotification{mode, unsolicited}).value());
    };

    aa::tools::ScreenGate gate{true};
    aa::tools::ScreenInputQueue input;
    input.set_visible(false);
    std::uint64_t broker_gen_installed{0};
    const auto pump_gate = [&] {
        (void)broker.poll(server);
        aa::wireless_receiver::sync_managed_video_broker(broker, control, true);
        if (!control.screen_gate_open() || !broker.has_connection()) {
            if (outlet.attached()) outlet.clear_producer();
            broker_gen_installed = 0;
        } else if (broker.generation() != broker_gen_installed || !outlet.attached()) {
            auto borrowed = broker.borrow();
            ASSERT_TRUE(borrowed.has_value());
            outlet.install(std::move(borrowed.value()));
            broker_gen_installed = broker.generation();
        }
        const auto gen = control.screen_generation();
        ASSERT_TRUE(gate.service(gen, session, outlet,
                                 [&](bool visible) { (void)input.set_visible(visible); }));
        if (gate.closed_at(gen) && !outlet.attached()) {
            control.report_screen_receiver_retired(gen);
        }
    };

    // Managed session starts with gate closed and NO video consumer.
    pump_gate();
    EXPECT_FALSE(gate.visible());
    ASSERT_NO_FATAL_FAILURE(receive(99, p::encode(p::AvSinkSetup{p::AvSinkCodec::h264}).value()));
    last_focus(p::VideoFocusMode::native, true);
    ASSERT_NO_FATAL_FAILURE(receive(99, p::encode(p::AvSinkStart{-7, 0}).value()));
    ASSERT_NO_FATAL_FAILURE(receive(100, p::encode(p::AvSinkSetup{p::AvSinkCodec::pcm}).value()));
    ASSERT_NO_FATAL_FAILURE(receive(100, p::encode(p::AvSinkStart{8, 0}).value()));
    ASSERT_TRUE(session.apply(aa::session::Event::negotiation_succeeded));

    // Audio plays while video is hidden and input is dropped.
    std::vector<std::byte> init_pcm(14);
    init_pcm.back() = std::byte{0x42};
    receive(100, init_pcm);
    ASSERT_EQ(audio.payloads.size(), 1U);
    input.push(aa::ipc::KeyEvent{66, true});
    EXPECT_FALSE(input.pop());
    EXPECT_FALSE(session.submit_input(aa::ipc::KeyEvent{66, true}));

    const auto opens = session.channel_opens();
    const auto auth = session.auth_completes();
    const auto picture = [&](std::size_t index) {
        std::vector<std::byte> payload(10);
        for (auto byte : fixture[index].data) payload.push_back(static_cast<std::byte>(byte));
        receive(99, std::move(payload));
    };

    std::uint64_t last_frame{0};
    std::vector<std::uint64_t> decoded;
    for (unsigned kill = 1; kill <= 10; ++kill) {
        SCOPED_TRACE(kill);
        auto ui = connect_ui_and_poll(sock_path, server, broker);
        ASSERT_TRUE(ui.has_value());
        pump_gate();
        EXPECT_TRUE(gate.visible());
        EXPECT_EQ(broker.active_attachment(), kill);
        last_focus(p::VideoFocusMode::projected, true);

        // Input allowed while open; delta ignored before first IDR; IDR decoded.
        input.push(aa::ipc::KeyEvent{66, true});
        ASSERT_TRUE(input.pop().has_value());
        ASSERT_TRUE(session.submit_input(aa::ipc::KeyEvent{66, false}));
        outlet.set_presentation_delay(0ms);
        picture(1);
        EXPECT_EQ(ui.value().receive(Milliseconds{0}).error().code(), aa::ErrorCode::timeout);
        picture(0);
        const auto next = ui.value().receive(Milliseconds{500});
        ASSERT_TRUE(next.has_value());
        ASSERT_EQ(next.value(), aa::ipc::ReceiveStatus::complete);
        const auto& unit = ui.value().access_unit();
        ASSERT_TRUE(unit.idr);
        ASSERT_GT(unit.frame, last_frame);
        last_frame = unit.frame;

        aa::consumer::DecodeConfig dcfg{};
        dcfg.caps = {1280, 720, 30};
        dcfg.backend = aa::consumer::DecodeBackend::software;
        dcfg.on_frame = [&](const aa::consumer::DecodedFrame& frame) { decoded.push_back(frame.frame); };
        auto decoder = aa::consumer::DecodeHelper::open(std::move(dcfg));
        ASSERT_TRUE(decoder.has_value());
        ASSERT_TRUE(decoder.value().submit(unit));
        ASSERT_TRUE(decoder.value().end_of_stream());
        for (int i = 0; i < 100 && decoded.size() < kill; ++i) {
            ASSERT_TRUE(decoder.value().pump(Milliseconds{20}));
        }
        ASSERT_EQ(decoded.size(), kill);

        // Queue a held frame + input, then kill the UI (close socket).
        outlet.set_presentation_delay(100ms);
        picture(0);
        ASSERT_TRUE(outlet.has_pending());
        input.push(aa::ipc::KeyEvent{66, true});
        ui.value().close();
        pump_gate();
        EXPECT_FALSE(gate.visible());
        EXPECT_FALSE(outlet.has_pending());
        EXPECT_FALSE(input.pop());
        EXPECT_FALSE(session.submit_input(aa::ipc::KeyEvent{66, true}));
        EXPECT_EQ(control.screen_retiring_attachment(), kill);
        last_focus(p::VideoFocusMode::native, true);

        // Phone request for projected focus while hidden gets native; audio keeps flowing.
        receive(99, p::encode(p::VideoFocusRequest{p::VideoFocusMode::projected}).value());
        last_focus(p::VideoFocusMode::native, false);
        picture(0);
        std::vector<std::byte> pcm(14);
        pcm.back() = static_cast<std::byte>(kill);
        receive(100, pcm);
        ASSERT_EQ(audio.payloads.size(), kill + 1);
        EXPECT_EQ(audio.payloads.back().back(), pcm.back());

        // Same AAP session, no transport or audio reset.
        EXPECT_EQ(session.state(), aa::session::State::active);
        EXPECT_EQ(session.auth_completes(), auth);
        EXPECT_EQ(session.channel_opens(), opens);

        // Infotainment confirms old generation retired so next kill cycle can attach.
        ASSERT_TRUE(control.confirm_screen_retired(creds.owner, 101, screen_grant.value(), kill).has_value());
        pump_gate();
        EXPECT_EQ(control.screen_retiring_attachment(), 0ULL);
    }
    EXPECT_EQ(decoded.size(), 10U);
}

TEST_P(ScreenGateReplay, ManagedCrashWithGpuWorkPendingAndDisconnectedAliveUiAndRevoke) {
    using namespace std::chrono_literals;
    const auto fixture = aatestreceiver::parse_annexb_units(
        aa::videotest::load_media_fixture("h264_720p30_baseline_90f.h264"));
    ASSERT_EQ(fixture.size(), 90U);

    ShortSocketDir sock_dir;
    ASSERT_FALSE(sock_dir.dir.empty());
    const aa::ipc::VideoSocketPath sock_path{(sock_dir.dir / "v.sock").string()};
    auto server_res = aa::ipc::VideoServer::listen(sock_path, {{}, aa::ipc::current_uid(), true});
    ASSERT_TRUE(server_res.has_value());
    auto& server = server_res.value();

    aa::wireless_receiver::ManagedVideoBroker broker;
    broker.set_serialized(true);

    ManagedScreenTestCreds creds;
    ManagedScreenTestEvents events;
    ManagedScreenTestIds ids;
    ManagedScreenTestPhones phones;
    aa::ipc::ControlService control{
        {1000, true, {aa::ipc::ResourceMode::managed, creds.name.value}, 202},
        {creds, events, ids, phones}};
    clear_screen_baselines(*control.resource_grants());
    ASSERT_TRUE(control.register_consumer(creds.owner, creds.name).has_value());
    ASSERT_TRUE(control.resume_grants(creds.owner, 202, 1).has_value());
    if (GetParam() == aa::session::LinkKind::wireless) {
        ASSERT_TRUE(control.grant_resource(creds.owner, 202, "wifi", 0, 0, {}).has_value());
        ASSERT_TRUE(control.grant_resource(creds.owner, 202, "bluetooth", 0, 0, {}).has_value());
        ASSERT_TRUE(control.start_session(creds.owner, 202, "wireless", {8}).has_value());
    } else {
        ASSERT_TRUE(control.start_session(creds.owner, 202, "wired", {7}).has_value());
    }
    const auto screen_grant = control.grant_resource(creds.owner, 202, "screen", 0, 0, {});
    ASSERT_TRUE(screen_grant.has_value());

    aa::session::test::MapTrustStore trust;
    const aa::trust::PhoneIdentity phone{"managed-gpu-pending"};
    trust.set(phone, aa::trust::Decision::approved);
    aa::session::test::ManualClock clock;
    wiredtest::CaptureSink capture;
    aa::diagnostics::Diagnostics diagnostics{capture};
    wiredtest::ScriptedTransport transport;
    wiredtest::RecordingSink audio;
    VideoOutlet outlet{[](const std::string&) {}};
    aa::app::WiredSessionConfig config;
    config.lifecycle.link = GetParam();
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
        for (auto& frame : frames.value()) transport.push_inbound(std::move(frame));
        ASSERT_TRUE(session.poll_transport());
    };
    const auto picture = [&](std::size_t index) {
        std::vector<std::byte> payload(10);
        for (auto byte : fixture[index].data) payload.push_back(static_cast<std::byte>(byte));
        receive(99, std::move(payload));
    };

    aa::tools::ScreenGate gate{true};
    aa::tools::ScreenInputQueue input;
    input.set_visible(false);
    std::uint64_t broker_gen_installed{0};
    const auto pump_gate = [&] {
        (void)broker.poll(server);
        aa::wireless_receiver::sync_managed_video_broker(broker, control, true);
        if (!control.screen_gate_open() || !broker.has_connection()) {
            if (outlet.attached()) outlet.clear_producer();
            broker_gen_installed = 0;
        } else if (broker.generation() != broker_gen_installed || !outlet.attached()) {
            auto borrowed = broker.borrow();
            ASSERT_TRUE(borrowed.has_value());
            outlet.install(std::move(borrowed.value()));
            broker_gen_installed = broker.generation();
        }
        const auto gen = control.screen_generation();
        ASSERT_TRUE(gate.service(gen, session, outlet,
                                 [&](bool visible) { (void)input.set_visible(visible); }));
        if (gate.closed_at(gen) && !outlet.attached()) {
            control.report_screen_receiver_retired(gen);
        }
    };

    pump_gate();
    ASSERT_NO_FATAL_FAILURE(receive(99, p::encode(p::AvSinkSetup{p::AvSinkCodec::h264}).value()));
    ASSERT_NO_FATAL_FAILURE(receive(99, p::encode(p::AvSinkStart{-7, 0}).value()));
    ASSERT_NO_FATAL_FAILURE(receive(100, p::encode(p::AvSinkSetup{p::AvSinkCodec::pcm}).value()));
    ASSERT_NO_FATAL_FAILURE(receive(100, p::encode(p::AvSinkStart{8, 0}).value()));
    ASSERT_TRUE(session.apply(aa::session::Event::negotiation_succeeded));

    // 1. UI 1 attaches and opens gate, then crashes with GPU work still pending.
    auto ui1 = connect_ui_and_poll(sock_path, server, broker);
    ASSERT_TRUE(ui1.has_value());
    pump_gate();
    ASSERT_TRUE(gate.visible());
    ui1.value().close();
    pump_gate();
    EXPECT_FALSE(gate.visible());
    EXPECT_EQ(control.screen_retiring_attachment(), 1ULL);

    // 2. UI 2 connects while GPU work for UI 1 is still pending: UI 2 MUST wait with gate closed.
    auto ui2 = connect_ui_and_poll(sock_path, server, broker);
    ASSERT_TRUE(ui2.has_value());
    pump_gate();
    EXPECT_FALSE(gate.visible());
    EXPECT_TRUE(broker.has_waiting_connection());
    EXPECT_EQ(broker.waiting_attachment(), 2ULL);
    picture(0);
    EXPECT_EQ(ui2.value().receive(Milliseconds{0}).error().code(), aa::ErrorCode::timeout);
    EXPECT_FALSE(session.submit_input(aa::ipc::KeyEvent{66, true}));
    // Wrong attachment confirmation fails closed and leaves UI 2 waiting.
    EXPECT_EQ(control.confirm_screen_retired(creds.owner, 202, screen_grant.value(), 2).error().code(),
              aa::ErrorCode::ipc_stale_state);
    pump_gate();
    EXPECT_FALSE(gate.visible());

    // Confirming generation 1 promotes UI 2 and opens the gate.
    ASSERT_TRUE(control.confirm_screen_retired(creds.owner, 202, screen_grant.value(), 1).has_value());
    pump_gate();
    EXPECT_TRUE(gate.visible());
    EXPECT_EQ(broker.active_attachment(), 2ULL);
    picture(0);
    const auto ui2_frame = ui2.value().receive(Milliseconds{500});
    ASSERT_TRUE(ui2_frame.has_value());
    EXPECT_EQ(ui2_frame.value(), aa::ipc::ReceiveStatus::complete);

    // 3. Disconnected-but-alive UI: UI 2 stays open when UI 3 connects.
    // Receiver closes UI 2, retires generation 2, and holds UI 3 inactive until confirmed.
    auto ui3 = connect_ui_and_poll(sock_path, server, broker);
    ASSERT_TRUE(ui3.has_value());
    pump_gate();
    EXPECT_FALSE(gate.visible());
    EXPECT_EQ(control.screen_retiring_attachment(), 2ULL);
    EXPECT_TRUE(broker.has_waiting_connection());
    EXPECT_EQ(broker.waiting_attachment(), 3ULL);
    picture(0);
    EXPECT_EQ(ui3.value().receive(Milliseconds{0}).error().code(), aa::ErrorCode::timeout);
    ASSERT_TRUE(control.confirm_screen_retired(creds.owner, 202, screen_grant.value(), 2).has_value());
    pump_gate();
    EXPECT_TRUE(gate.visible());
    EXPECT_EQ(broker.active_attachment(), 3ULL);

    // 4. Screen revoke removes use at once without ending AAP session or audio.
    const auto revoked = control.revoke_resource(creds.owner, 202, "screen", screen_grant.value(), 500, "user");
    ASSERT_TRUE(revoked.has_value());
    EXPECT_EQ(revoked.value().at("state"), "revoking");
    pump_gate();
    EXPECT_FALSE(gate.visible());
    EXPECT_FALSE(broker.has_connection());
    EXPECT_EQ(session.state(), aa::session::State::active);
    std::vector<std::byte> pcm(14);
    pcm.back() = std::byte{0x77};
    receive(100, pcm);
    ASSERT_EQ(audio.payloads.size(), 1U);
    ASSERT_TRUE(control.confirm_screen_retired(creds.owner, 202, screen_grant.value(), 3).has_value());
    const auto res = control.get_resources(creds.owner);
    ASSERT_TRUE(res.has_value());
    EXPECT_EQ(res.value().at("screen.state"), "idle");
}

TEST_P(ScreenGateReplay, ToggleEscalationRunsOnlyWhileGateOpenAndFailedRestoreWhileClosedDoesNotEndSession) {
    using namespace std::chrono_literals;
    aa::session::test::MapTrustStore trust;
    const aa::trust::PhoneIdentity phone{"toggle-escalation-gate"};
    trust.set(phone, aa::trust::Decision::approved);
    aa::session::test::ManualClock clock;
    wiredtest::CaptureSink capture;
    aa::diagnostics::Diagnostics diagnostics{capture};
    wiredtest::ScriptedTransport transport;
    VideoOutlet outlet{[](const std::string&) {}};
    aa::app::WiredSessionConfig config;
    config.lifecycle.link = GetParam();
    aa::app::WiredSession session{{trust, clock, diagnostics}, config};
    unsigned transitions{};
    outlet.set_idr_recovery({
        [&] { return session.video_projecting(); },
        [&] { return session.request_video_idr(); },
        [&] { return std::chrono::steady_clock::time_point{std::chrono::nanoseconds{clock.now().count}}; },
        [&](bool focus_transition) {
            if (focus_transition) ++transitions;
            return session.request_video_idr(focus_transition);
        },
        aa::ipc::IdrRecoveryStrategy::auto_escalate,
    });
    ASSERT_TRUE(session.configure(wiredtest::golden_services()));
    ASSERT_TRUE(session.register_av_sink(p::ChannelRole::video, outlet));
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
        for (auto& frame : frames.value()) transport.push_inbound(std::move(frame));
        ASSERT_TRUE(session.poll_transport());
    };

    aa::tools::ScreenGate gate{true};
    ASSERT_TRUE(gate.service(1, session, outlet, [](bool) {}));
    ASSERT_NO_FATAL_FAILURE(receive(99, p::encode(p::AvSinkSetup{p::AvSinkCodec::h264}).value()));
    ASSERT_NO_FATAL_FAILURE(receive(99, p::encode(p::AvSinkStart{-7, 0}).value()));
    ASSERT_TRUE(session.apply(aa::session::Event::negotiation_succeeded));

    auto pair = videotest::make_pair({});
    ASSERT_TRUE(pair.has_value());
    outlet.install(std::move(pair.value().producer));

    // While gate is closed: advancing time and requesting IDR never triggers toggle escalation.
    const auto sent_while_closed = transport.sent_count();
    for (int i = 0; i < 6; ++i) {
        clock.advance({2'000'000'000});
        ASSERT_TRUE(outlet.service_pending());
        const auto ext = outlet.request_idr_external("closed_test");
        ASSERT_TRUE(ext.has_value());
        EXPECT_FALSE(ext.value());
    }
    EXPECT_EQ(transitions, 0U);
    EXPECT_EQ(transport.sent_count(), sent_while_closed);

    // Open gate: toggle escalation is allowed.
    ASSERT_TRUE(gate.service(2, session, outlet, [](bool) {}));
    EXPECT_TRUE(gate.visible());
    // Simulate gate closing mid-toggle (after native focus is sent) with a failed restore write:
    // the failed restore while closed must NOT fail or end the session.
    unsigned sends_seen = 0;
    transport.on_send = [&]() -> aa::core::Result<void> {
        ++sends_seen;
        if (sends_seen == 1) {
            // Gate closes during the first (native) focus write.
            (void)session.set_screen_visible(false);
            return {};
        }
        return aa::Error{aa::ErrorCode::transport_io};
    };
    const auto toggle = session.request_video_idr(true);
    EXPECT_TRUE(toggle.has_value());
    EXPECT_FALSE(session.failure().has_value());
    EXPECT_EQ(session.state(), aa::session::State::active);
}

TEST_P(ScreenGateReplay, ManagedReplacementRetiresLiveInputSocketAndAcceptsNewSender) {
    using namespace std::chrono_literals;
    ShortSocketDir sock_dir;
    ASSERT_FALSE(sock_dir.dir.empty());
    const aa::ipc::VideoSocketPath vsock{(sock_dir.dir / "v.sock").string()};
    const aa::ipc::InputSocketPath isock{(sock_dir.dir / "i.sock").string()};
    auto vserver_res = aa::ipc::VideoServer::listen(vsock, {{}, aa::ipc::current_uid(), true});
    ASSERT_TRUE(vserver_res.has_value());
    auto& vserver = vserver_res.value();
    auto iserver_res = aa::ipc::InputServer::listen(isock, {aa::ipc::current_uid()});
    ASSERT_TRUE(iserver_res.has_value());
    auto& iserver = iserver_res.value();

    aa::wireless_receiver::ManagedVideoBroker broker;
    broker.set_serialized(true);

    ManagedScreenTestCreds creds;
    ManagedScreenTestEvents events;
    ManagedScreenTestIds ids;
    ManagedScreenTestPhones phones;
    aa::ipc::ControlService control{
        {1000, true, {aa::ipc::ResourceMode::managed, creds.name.value}, 303},
        {creds, events, ids, phones}};
    clear_screen_baselines(*control.resource_grants());
    ASSERT_TRUE(control.register_consumer(creds.owner, creds.name).has_value());
    ASSERT_TRUE(control.resume_grants(creds.owner, 303, 1).has_value());
    if (GetParam() == aa::session::LinkKind::wireless) {
        ASSERT_TRUE(control.grant_resource(creds.owner, 303, "wifi", 0, 0, {}).has_value());
        ASSERT_TRUE(control.grant_resource(creds.owner, 303, "bluetooth", 0, 0, {}).has_value());
        ASSERT_TRUE(control.start_session(creds.owner, 303, "wireless", {8}).has_value());
    } else {
        ASSERT_TRUE(control.start_session(creds.owner, 303, "wired", {7}).has_value());
    }
    const auto screen_grant = control.grant_resource(creds.owner, 303, "screen", 0, 0, {});
    ASSERT_TRUE(screen_grant.has_value());

    aa::session::test::MapTrustStore trust;
    const aa::trust::PhoneIdentity phone{"managed-input-retire"};
    trust.set(phone, aa::trust::Decision::approved);
    aa::session::test::ManualClock clock;
    wiredtest::CaptureSink capture;
    aa::diagnostics::Diagnostics diagnostics{capture};
    wiredtest::ScriptedTransport transport;
    VideoOutlet outlet{[](const std::string&) {}};
    aa::app::WiredSessionConfig config;
    config.lifecycle.link = GetParam();
    aa::app::WiredSession session{{trust, clock, diagnostics}, config};
    ASSERT_TRUE(session.configure(wiredtest::golden_services()));
    ASSERT_TRUE(session.register_av_sink(p::ChannelRole::video, outlet));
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
        for (auto& frame : frames.value()) transport.push_inbound(std::move(frame));
        ASSERT_TRUE(session.poll_transport());
    };
    ASSERT_NO_FATAL_FAILURE(receive(99, p::encode(p::AvSinkSetup{p::AvSinkCodec::h264}).value()));
    ASSERT_NO_FATAL_FAILURE(receive(99, p::encode(p::AvSinkStart{-7, 0}).value()));
    ASSERT_TRUE(session.apply(aa::session::Event::negotiation_succeeded));

    aa::tools::ScreenGate gate{true};
    aa::tools::ScreenInputQueue input_queue;
    input_queue.set_gate(false, 0);
    std::atomic<bool> input_running{true};
    std::atomic<bool> input_endpoint_live{false};
    std::atomic<std::uint64_t> input_retired_epoch{0};
    std::thread input_thread([&] {
        while (input_running.load()) {
            aa::tools::run_managed_wired_input_iteration(
                iserver, input_queue, input_running, input_endpoint_live, input_retired_epoch);
        }
    });
    struct JoinInput {
        std::atomic<bool>& running;
        std::thread& t;
        ~JoinInput() {
            running.store(false);
            if (t.joinable()) t.join();
        }
    } join_input{input_running, input_thread};

    std::function<void()> before_open_hook;
    std::uint64_t broker_gen_installed{0};
    const auto pump_gate = [&] {
        (void)broker.poll(vserver);
        aa::wireless_receiver::sync_managed_video_broker(broker, control, true);
        if (!control.screen_gate_open() || !broker.has_connection()) {
            if (outlet.attached()) outlet.clear_producer();
            broker_gen_installed = 0;
        } else if (broker.generation() != broker_gen_installed || !outlet.attached()) {
            auto borrowed = broker.borrow();
            ASSERT_TRUE(borrowed.has_value());
            outlet.install(std::move(borrowed.value()));
            broker_gen_installed = broker.generation();
        }
        const auto gen = control.screen_generation();
        const auto attachment = control.screen_active_attachment();
        const auto open_gen = control.screen_open_generation();
        ASSERT_TRUE(gate.service(gen, session, outlet, [&](bool visible) {
            if (visible && before_open_hook) {
                auto hook = std::move(before_open_hook);
                before_open_hook = {};
                hook();
            }
            (void)input_queue.set_gate(visible, visible ? attachment : 0ULL,
                                       visible ? open_gen : 0U);
        }));
        const bool input_retired =
            !input_endpoint_live.load(std::memory_order_acquire) &&
            input_retired_epoch.load(std::memory_order_acquire) >= input_queue.snapshot().epoch;
        if (gate.closed_at(gen) && !outlet.attached() && input_retired) {
            control.report_screen_receiver_retired(gen);
        }
    };

    // UI 1 connects to both video.sock and input.sock; gate opens and UI 1's input arrives.
    auto ui1_video = connect_ui_and_poll(vsock, vserver, broker);
    ASSERT_TRUE(ui1_video.has_value());
    EXPECT_EQ(ui1_video.value().attachment_generation(), 1ULL);
    pump_gate();
    ASSERT_TRUE(gate.visible());

    aa::ipc::InputSender ui1_input;
    ui1_input.attach(isock, aa::ipc::current_uid(), ui1_video.value().attachment_generation());
    ASSERT_TRUE(ui1_input.send(aa::ipc::KeyEvent{66, true}).has_value());
    std::optional<aa::ipc::InputEvent> first_ev;
    for (int i = 0; i < 100 && !first_ev; ++i) {
        first_ev = input_queue.pop();
        if (!first_ev) std::this_thread::sleep_for(5ms);
    }
    ASSERT_TRUE(first_ev.has_value());
    ASSERT_TRUE(session.submit_input(*first_ev).has_value());

    // UI 1 closes ONLY video.sock while keeping ui1_input's socket OPEN!
    ui1_video.value().close();
    const auto until = std::chrono::steady_clock::now() + 2s;
    while (std::chrono::steady_clock::now() < until) {
        pump_gate();
        if (!input_endpoint_live.load(std::memory_order_acquire) &&
            input_retired_epoch.load(std::memory_order_acquire) >= input_queue.snapshot().epoch) {
            break;
        }
        std::this_thread::sleep_for(5ms);
    }
    pump_gate();
    EXPECT_FALSE(gate.visible());
    EXPECT_FALSE(input_endpoint_live.load(std::memory_order_acquire));
    EXPECT_EQ(control.screen_retiring_attachment(), 1ULL);

    // Synchronized interleaving: real InputSender reconnect from stale UI 1
    // (bound to generation 1) and an un-bound standalone-style sender BOTH land
    // right before set_gate(true, 2). Neither may survive into the reopened gate.
    aa::ipc::InputSender unbound_sender;
    unbound_sender.attach(isock, aa::ipc::current_uid());
    bool pre_open_fired = false;
    before_open_hook = [&] {
        (void)ui1_input.send(aa::ipc::KeyEvent{66, false});
        (void)ui1_input.send(aa::ipc::KeyEvent{68, true});
        (void)unbound_sender.send(aa::ipc::KeyEvent{69, true});
        pre_open_fired = true;
    };

    // Confirm UI 1 retired and attach UI 2 (video + input): zero old events
    // forwarded across reopen, and UI 2's input works!
    ASSERT_TRUE(control.confirm_screen_retired(creds.owner, 303, screen_grant.value(), 1).has_value());
    auto ui2_video = connect_ui_and_poll(vsock, vserver, broker);
    ASSERT_TRUE(ui2_video.has_value());
    EXPECT_EQ(ui2_video.value().attachment_generation(), 2ULL);
    pump_gate();
    ASSERT_TRUE(pre_open_fired);
    ASSERT_TRUE(gate.visible());
    std::this_thread::sleep_for(60ms);
    EXPECT_FALSE(input_queue.pop().has_value());

    aa::ipc::InputSender ui2_input;
    ui2_input.attach(isock, aa::ipc::current_uid(), ui2_video.value().attachment_generation());
    ASSERT_TRUE(ui2_input.send(aa::ipc::KeyEvent{67, true}).has_value());
    std::optional<aa::ipc::InputEvent> second_ev;
    for (int i = 0; i < 100 && !second_ev; ++i) {
        second_ev = input_queue.pop();
        if (!second_ev) std::this_thread::sleep_for(5ms);
    }
    ASSERT_TRUE(second_ev.has_value());
    ASSERT_TRUE(std::holds_alternative<aa::ipc::KeyEvent>(*second_ev));
    EXPECT_EQ(std::get<aa::ipc::KeyEvent>(*second_ev).keycode, 67U);
    EXPECT_TRUE(session.submit_input(*second_ev).has_value());
}

TEST(ScreenGateWired, PauseBetweenVisibilityAndEpochAdmitsZeroStaleEventsOnInheritedListener) {
    using namespace std::chrono_literals;
    ShortSocketDir sock_dir;
    ASSERT_FALSE(sock_dir.dir.empty());
    const aa::ipc::VideoSocketPath vsock{(sock_dir.dir / "v.sock").string()};
    const aa::ipc::InputSocketPath isock{(sock_dir.dir / "i.sock").string()};
    auto vserver_res = aa::ipc::VideoServer::listen(vsock, {{}, aa::ipc::current_uid(), true});
    ASSERT_TRUE(vserver_res.has_value());
    auto& vserver = vserver_res.value();

    // Exercise the inherited wired listener path (InputServer::adopt_listener).
    auto supervisor_iserver = aa::ipc::InputServer::listen(isock, {aa::ipc::current_uid()});
    ASSERT_TRUE(supervisor_iserver.has_value());
    const int dup_fd = ::fcntl(supervisor_iserver.value().native_handle(), F_DUPFD_CLOEXEC, 3);
    ASSERT_GE(dup_fd, 0);
    auto adopted_iserver = aa::ipc::InputServer::adopt_listener(dup_fd, {aa::ipc::current_uid()});
    ASSERT_TRUE(adopted_iserver.has_value());
    auto& iserver = adopted_iserver.value();

    aa::wireless_receiver::ManagedVideoBroker broker;
    broker.set_serialized(true);

    ManagedScreenTestCreds creds;
    ManagedScreenTestEvents events;
    ManagedScreenTestIds ids;
    ManagedScreenTestPhones phones;
    aa::ipc::ControlService control{
        {1000, true, {aa::ipc::ResourceMode::managed, creds.name.value}, 404},
        {creds, events, ids, phones}};
    clear_screen_baselines(*control.resource_grants());
    ASSERT_TRUE(control.register_consumer(creds.owner, creds.name).has_value());
    ASSERT_TRUE(control.resume_grants(creds.owner, 404, 1).has_value());
    ASSERT_TRUE(control.start_session(creds.owner, 404, "wired", {7}).has_value());
    const auto screen_grant = control.grant_resource(creds.owner, 404, "screen", 0, 0, {});
    ASSERT_TRUE(screen_grant.has_value());

    aa::session::test::MapTrustStore trust;
    const aa::trust::PhoneIdentity phone{"managed-wired-pause-race"};
    trust.set(phone, aa::trust::Decision::approved);
    aa::session::test::ManualClock clock;
    wiredtest::CaptureSink capture;
    aa::diagnostics::Diagnostics diagnostics{capture};
    wiredtest::ScriptedTransport transport;
    VideoOutlet outlet{[](const std::string&) {}};
    aa::app::WiredSessionConfig config;
    config.lifecycle.link = aa::session::LinkKind::wired;
    aa::app::WiredSession session{{trust, clock, diagnostics}, config};
    ASSERT_TRUE(session.configure(wiredtest::golden_services()));
    ASSERT_TRUE(session.register_av_sink(p::ChannelRole::video, outlet));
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
        for (auto& frame : frames.value()) transport.push_inbound(std::move(frame));
        ASSERT_TRUE(session.poll_transport());
    };
    ASSERT_NO_FATAL_FAILURE(receive(99, p::encode(p::AvSinkSetup{p::AvSinkCodec::h264}).value()));
    ASSERT_NO_FATAL_FAILURE(receive(99, p::encode(p::AvSinkStart{-7, 0}).value()));
    ASSERT_TRUE(session.apply(aa::session::Event::negotiation_succeeded));

    aa::tools::ScreenGate gate{true};
    aa::tools::ScreenInputQueue input_queue;
    input_queue.set_gate(false, 0);

    // Synchronized barrier: pause the wired input thread immediately after it
    // reads its atomic snapshot while UI 1 is open, then close UI 1, reconnect
    // UI 1's real InputSender, confirm retirement, attach UI 2, and reopen the
    // gate before releasing the input thread.
    std::mutex pause_mutex;
    std::condition_variable pause_cv;
    bool arm_pause = false;
    bool paused_at_snapshot = false;
    bool release_pause = false;

    std::atomic<bool> input_running{true};
    std::atomic<bool> input_endpoint_live{false};
    std::atomic<std::uint64_t> input_retired_epoch{0};
    std::thread input_thread([&] {
        while (input_running.load()) {
            aa::tools::run_managed_wired_input_iteration(
                iserver, input_queue, input_running, input_endpoint_live, input_retired_epoch, {},
                [&](const aa::tools::ScreenInputGate& snap) {
                    std::unique_lock lock(pause_mutex);
                    if (arm_pause && snap.visible && snap.attachment == 1ULL) {
                        arm_pause = false;
                        paused_at_snapshot = true;
                        pause_cv.notify_all();
                        pause_cv.wait(lock, [&] { return release_pause || !input_running.load(); });
                    }
                });
        }
    });
    struct JoinInput {
        std::atomic<bool>& running;
        std::mutex& m;
        std::condition_variable& cv;
        bool& release;
        std::thread& t;
        ~JoinInput() {
            running.store(false);
            {
                std::lock_guard lock(m);
                release = true;
            }
            cv.notify_all();
            if (t.joinable()) t.join();
        }
    } join_input{input_running, pause_mutex, pause_cv, release_pause, input_thread};

    std::uint64_t broker_gen_installed{0};
    const auto pump_gate = [&] {
        (void)broker.poll(vserver);
        aa::wireless_receiver::sync_managed_video_broker(broker, control, true);
        if (!control.screen_gate_open() || !broker.has_connection()) {
            if (outlet.attached()) outlet.clear_producer();
            broker_gen_installed = 0;
        } else if (broker.generation() != broker_gen_installed || !outlet.attached()) {
            auto borrowed = broker.borrow();
            ASSERT_TRUE(borrowed.has_value());
            outlet.install(std::move(borrowed.value()));
            broker_gen_installed = broker.generation();
        }
        const auto gen = control.screen_generation();
        const auto attachment = control.screen_active_attachment();
        const auto open_gen = control.screen_open_generation();
        ASSERT_TRUE(gate.service(gen, session, outlet, [&](bool visible) {
            (void)input_queue.set_gate(visible, visible ? attachment : 0ULL,
                                       visible ? open_gen : 0U);
        }));
        const bool input_retired =
            !input_endpoint_live.load(std::memory_order_acquire) &&
            input_retired_epoch.load(std::memory_order_acquire) >= input_queue.snapshot().epoch;
        if (gate.closed_at(gen) && !outlet.attached() && input_retired) {
            control.report_screen_receiver_retired(gen);
        }
    };

    // 1. UI 1 attaches (gen 1) and gate opens.
    auto ui1_video = connect_ui_and_poll(vsock, vserver, broker);
    ASSERT_TRUE(ui1_video.has_value());
    ASSERT_EQ(ui1_video.value().attachment_generation(), 1ULL);
    pump_gate();
    ASSERT_TRUE(gate.visible());

    // Arm the pause right after the wired input thread's snapshot read.
    {
        std::unique_lock lock(pause_mutex);
        arm_pause = true;
        ASSERT_TRUE(pause_cv.wait_for(lock, 2s, [&] { return paused_at_snapshot; }));
    }

    // 2. While the input thread is paused after reading (visible=true, epoch=E1, attachment=1):
    //    close UI 1's video, let UI 1's real InputSender connect & queue stale input,
    //    confirm UI 1 retired, attach UI 2 (gen 2), and reopen the gate!
    ui1_video.value().close();
    pump_gate();
    EXPECT_FALSE(gate.visible());
    // Force receiver retirement proof since input_endpoint_live is false.
    control.report_screen_receiver_retired(control.screen_generation());

    aa::ipc::InputSender ui1_input;
    ui1_input.attach(isock, aa::ipc::current_uid(), ui1_video.value().attachment_generation());
    ASSERT_TRUE(ui1_input.send(aa::ipc::KeyEvent{66, false}).has_value());

    ASSERT_TRUE(control.confirm_screen_retired(creds.owner, 404, screen_grant.value(), 1).has_value());
    auto ui2_video = connect_ui_and_poll(vsock, vserver, broker);
    ASSERT_TRUE(ui2_video.has_value());
    ASSERT_EQ(ui2_video.value().attachment_generation(), 2ULL);
    pump_gate();
    ASSERT_TRUE(gate.visible());

    // 3. Release the paused input thread: it must reject UI 1's queued connection
    //    and forward zero hidden-period events, then admit UI 2's real InputSender.
    {
        std::lock_guard lock(pause_mutex);
        release_pause = true;
    }
    pause_cv.notify_all();
    std::this_thread::sleep_for(60ms);
    EXPECT_FALSE(input_queue.pop().has_value());

    aa::ipc::InputSender ui2_input;
    ui2_input.attach(isock, aa::ipc::current_uid(), ui2_video.value().attachment_generation());
    ASSERT_TRUE(ui2_input.send(aa::ipc::KeyEvent{67, true}).has_value());
    std::optional<aa::ipc::InputEvent> ev;
    for (int i = 0; i < 100 && !ev; ++i) {
        ev = input_queue.pop();
        if (!ev) std::this_thread::sleep_for(5ms);
    }
    ASSERT_TRUE(ev.has_value());
    ASSERT_TRUE(std::holds_alternative<aa::ipc::KeyEvent>(*ev));
    EXPECT_EQ(std::get<aa::ipc::KeyEvent>(*ev).keycode, 67U);
    EXPECT_TRUE(session.submit_input(*ev).has_value());
}

TEST(ScreenGateWired, SameAttachmentHideShowFencesHiddenReconnectOnInheritedListener) {
    using namespace std::chrono_literals;
    ShortSocketDir sock_dir;
    ASSERT_FALSE(sock_dir.dir.empty());
    const aa::ipc::VideoSocketPath vsock{(sock_dir.dir / "v.sock").string()};
    const aa::ipc::InputSocketPath isock{(sock_dir.dir / "i.sock").string()};
    auto vserver_res = aa::ipc::VideoServer::listen(vsock, {{}, aa::ipc::current_uid(), true});
    ASSERT_TRUE(vserver_res.has_value());
    auto& vserver = vserver_res.value();

    auto supervisor_iserver = aa::ipc::InputServer::listen(isock, {aa::ipc::current_uid()});
    ASSERT_TRUE(supervisor_iserver.has_value());
    const int dup_fd = ::fcntl(supervisor_iserver.value().native_handle(), F_DUPFD_CLOEXEC, 3);
    ASSERT_GE(dup_fd, 0);
    auto adopted_iserver = aa::ipc::InputServer::adopt_listener(dup_fd, {aa::ipc::current_uid()});
    ASSERT_TRUE(adopted_iserver.has_value());
    auto& iserver = adopted_iserver.value();

    aa::wireless_receiver::ManagedVideoBroker broker;
    broker.set_serialized(true);

    ManagedScreenTestCreds creds;
    ManagedScreenTestEvents events;
    ManagedScreenTestIds ids;
    ManagedScreenTestPhones phones;
    aa::ipc::ControlService control{
        {1000, true, {aa::ipc::ResourceMode::managed, creds.name.value}, 505},
        {creds, events, ids, phones}};
    clear_screen_baselines(*control.resource_grants());
    ASSERT_TRUE(control.register_consumer(creds.owner, creds.name).has_value());
    ASSERT_TRUE(control.resume_grants(creds.owner, 505, 1).has_value());
    ASSERT_TRUE(control.start_session(creds.owner, 505, "wired", {7}).has_value());
    const auto screen_grant = control.grant_resource(creds.owner, 505, "screen", 0, 0, {});
    ASSERT_TRUE(screen_grant.has_value());

    aa::session::test::MapTrustStore trust;
    const aa::trust::PhoneIdentity phone{"managed-wired-hide-show"};
    trust.set(phone, aa::trust::Decision::approved);
    aa::session::test::ManualClock clock;
    wiredtest::CaptureSink capture;
    aa::diagnostics::Diagnostics diagnostics{capture};
    wiredtest::ScriptedTransport transport;
    VideoOutlet outlet{[](const std::string&) {}};
    aa::app::WiredSessionConfig config;
    config.lifecycle.link = aa::session::LinkKind::wired;
    aa::app::WiredSession session{{trust, clock, diagnostics}, config};
    ASSERT_TRUE(session.configure(wiredtest::golden_services()));
    ASSERT_TRUE(session.register_av_sink(p::ChannelRole::video, outlet));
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
        for (auto& frame : frames.value()) transport.push_inbound(std::move(frame));
        ASSERT_TRUE(session.poll_transport());
    };
    ASSERT_NO_FATAL_FAILURE(receive(99, p::encode(p::AvSinkSetup{p::AvSinkCodec::h264}).value()));
    ASSERT_NO_FATAL_FAILURE(receive(99, p::encode(p::AvSinkStart{-7, 0}).value()));
    ASSERT_TRUE(session.apply(aa::session::Event::negotiation_succeeded));

    aa::tools::ScreenGate gate{true};
    aa::tools::ScreenInputQueue input_queue;
    input_queue.set_gate(false, 0, 0);
    std::atomic<bool> input_running{true};
    std::atomic<bool> input_endpoint_live{false};
    std::atomic<std::uint64_t> input_retired_epoch{0};
    std::thread input_thread([&] {
        while (input_running.load()) {
            aa::tools::run_managed_wired_input_iteration(
                iserver, input_queue, input_running, input_endpoint_live, input_retired_epoch);
        }
    });
    struct JoinInput {
        std::atomic<bool>& running;
        std::thread& t;
        ~JoinInput() {
            running.store(false);
            if (t.joinable()) t.join();
        }
    } join_input{input_running, input_thread};

    std::function<void()> before_open_hook;
    std::uint64_t broker_gen_installed{0};
    const auto pump_gate = [&] {
        (void)broker.poll(vserver);
        aa::wireless_receiver::sync_managed_video_broker(broker, control, true);
        if (!control.screen_gate_open() || !broker.has_connection()) {
            if (outlet.attached()) outlet.clear_producer();
            broker_gen_installed = 0;
        } else if (broker.generation() != broker_gen_installed || !outlet.attached()) {
            auto borrowed = broker.borrow();
            ASSERT_TRUE(borrowed.has_value());
            outlet.install(std::move(borrowed.value()));
            broker_gen_installed = broker.generation();
        }
        const auto gen = control.screen_generation();
        const auto attachment = control.screen_active_attachment();
        const auto open_gen = control.screen_open_generation();
        ASSERT_TRUE(gate.service(gen, session, outlet, [&](bool visible) {
            if (visible && before_open_hook) {
                auto hook = std::move(before_open_hook);
                before_open_hook = {};
                hook();
            }
            (void)input_queue.set_gate(visible, visible ? attachment : 0ULL,
                                       visible ? open_gen : 0U);
        }));
    };

    // 1. UI 1 connects (attachment 1, open_generation 1) and sends input.
    auto ui1_video = connect_ui_and_poll(vsock, vserver, broker);
    ASSERT_TRUE(ui1_video.has_value());
    ASSERT_EQ(ui1_video.value().attachment_generation(), 1ULL);
    pump_gate();
    ASSERT_TRUE(gate.visible());
    EXPECT_EQ(control.screen_open_generation(), 1U);
    {
        const auto res = control.get_resources(creds.owner);
        ASSERT_TRUE(res.has_value());
        EXPECT_EQ(res.value().at("screen.attachment"), "1");
        EXPECT_EQ(res.value().at("screen.open_generation"), "1");
    }

    aa::ipc::InputSender ui1_input;
    ui1_input.attach(isock, aa::ipc::current_uid(), 1ULL, 1U);
    ASSERT_TRUE(ui1_input.send(aa::ipc::KeyEvent{66, true}).has_value());
    std::optional<aa::ipc::InputEvent> first_ev;
    for (int i = 0; i < 100 && !first_ev; ++i) {
        first_ev = input_queue.pop();
        if (!first_ev) std::this_thread::sleep_for(5ms);
    }
    ASSERT_TRUE(first_ev.has_value());
    ASSERT_TRUE(session.submit_input(*first_ev).has_value());

    // 2. Hide via SetScreenVisible(false) WITHOUT retiring video attachment 1.
    ASSERT_TRUE(control.set_screen_visible(creds.owner, false).has_value());
    const auto hide_until = std::chrono::steady_clock::now() + 2s;
    while (std::chrono::steady_clock::now() < hide_until) {
        pump_gate();
        if (!input_endpoint_live.load(std::memory_order_acquire) &&
            input_retired_epoch.load(std::memory_order_acquire) >= input_queue.snapshot().epoch) {
            break;
        }
        std::this_thread::sleep_for(5ms);
    }
    EXPECT_FALSE(gate.visible());
    EXPECT_FALSE(input_endpoint_live.load(std::memory_order_acquire));
    EXPECT_EQ(control.screen_retiring_attachment(), 0ULL);
    EXPECT_EQ(control.screen_open_generation(), 0U);

    // 3. Synchronized interleaving: stale ui1_input (still bound to (1, 1))
    //    reconnects and queues events right before SetScreenVisible(true) opens
    //    (1, 2). None may survive into the reopened gate.
    bool pre_open_fired = false;
    before_open_hook = [&] {
        (void)ui1_input.send(aa::ipc::KeyEvent{66, false});
        (void)ui1_input.send(aa::ipc::KeyEvent{68, true});
        pre_open_fired = true;
    };
    ASSERT_TRUE(control.set_screen_visible(creds.owner, true).has_value());
    EXPECT_EQ(control.screen_open_generation(), 2U);
    {
        const auto res = control.get_resources(creds.owner);
        ASSERT_TRUE(res.has_value());
        EXPECT_EQ(res.value().at("screen.attachment"), "1");
        EXPECT_EQ(res.value().at("screen.open_generation"), "2");
        EXPECT_EQ(res.value().at("screen.gate"), "open");
    }
    pump_gate();
    ASSERT_TRUE(pre_open_fired);
    ASSERT_TRUE(gate.visible());
    std::this_thread::sleep_for(60ms);
    EXPECT_FALSE(input_queue.pop().has_value());

    // 4. Re-bind ui1_input with (1, 2): new input works on the same attachment.
    ui1_input.attach(isock, aa::ipc::current_uid(), 1ULL, 2U);
    ASSERT_TRUE(ui1_input.send(aa::ipc::KeyEvent{67, true}).has_value());
    std::optional<aa::ipc::InputEvent> second_ev;
    for (int i = 0; i < 100 && !second_ev; ++i) {
        second_ev = input_queue.pop();
        if (!second_ev) std::this_thread::sleep_for(5ms);
    }
    ASSERT_TRUE(second_ev.has_value());
    ASSERT_TRUE(std::holds_alternative<aa::ipc::KeyEvent>(*second_ev));
    EXPECT_EQ(std::get<aa::ipc::KeyEvent>(*second_ev).keycode, 67U);
    EXPECT_TRUE(session.submit_input(*second_ev).has_value());
}
} // namespace
