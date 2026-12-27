// SPDX-License-Identifier: GPL-3.0-or-later
#include "../../tools/ScreenGate.hpp"
#include "../../tools/wireless-receiver/ManagedVideo.hpp"
#include "../../tools/video_handoff.hpp"
#include "../../tools/aa-test-receiver/annexb_units.hpp"
#include "harness.hpp"
#include "../session/Fakes.hpp"
#include "../video_socket/large_au_fixture.hpp"
#include "../video_socket/pair.hpp"
#include <aa/consumer/Decode.hpp>
#include <aa/ipc/ControlService.hpp>
#include <aa/ipc/InputChannel.hpp>
#include <aa/ipc/InputSocket.hpp>
#include <gtest/gtest.h>
#include <array>
#include <condition_variable>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <mutex>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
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

namespace {

using aa::ipc::InputSender;
using aa::ipc::KeyEvent;

// One managed receiver incarnation driving the production wired input path:
// control service -> screen handoff packet -> ScreenGate/ScreenInputQueue ->
// input thread on the inherited listener. The socket directory outlives it, so a
// second rig on the same directory is a receiver restart.
class ManagedInputRig final {
public:
    ManagedInputRig(const ShortSocketDir& dir, std::uint64_t incarnation,
                    aa::session::LinkKind link = aa::session::LinkKind::wired)
        : vsock{(dir.dir / "v.sock").string()}, isock{(dir.dir / "i.sock").string()},
          incarnation_{incarnation},
          control{{1000, true, {aa::ipc::ResourceMode::managed, creds.name.value}, incarnation},
                  {creds, events, ids, phones}} {
        config_.lifecycle.link = link;
        session_.emplace(aa::app::WiredSessionDeps{trust_, clock_, diagnostics_}, config_);
    }
    ManagedInputRig(const ManagedInputRig&) = delete;
    ManagedInputRig& operator=(const ManagedInputRig&) = delete;
    ~ManagedInputRig() {
        running_.store(false);
        release_input_thread();
        if (input_thread_.joinable()) input_thread_.join();
        for (const int fd : handoff_) {
            if (fd >= 0) ::close(fd);
        }
    }

    void start() {
        auto video = aa::ipc::VideoServer::listen(vsock, {{}, aa::ipc::current_uid(), true});
        ASSERT_TRUE(video.has_value());
        vserver_.emplace(std::move(video.value()));
        auto input = aa::ipc::InputServer::listen(isock, {aa::ipc::current_uid()});
        ASSERT_TRUE(input.has_value());
        supervisor_input_.emplace(std::move(input.value()));
        const int inherited = ::fcntl(supervisor_input_->native_handle(), F_DUPFD_CLOEXEC, 3);
        ASSERT_GE(inherited, 0);
        auto adopted = aa::ipc::InputServer::adopt_listener(inherited, {aa::ipc::current_uid()});
        ASSERT_TRUE(adopted.has_value());
        worker_input_.emplace(std::move(adopted.value()));
        ASSERT_EQ(::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, handoff_), 0);
        broker.set_serialized(true);

        clear_screen_baselines(*control.resource_grants());
        ASSERT_TRUE(control.register_consumer(creds.owner, creds.name).has_value());
        ASSERT_TRUE(control.resume_grants(creds.owner, incarnation_, 1).has_value());
        if (config_.lifecycle.link == aa::session::LinkKind::wireless) {
            ASSERT_TRUE(control.grant_resource(creds.owner, incarnation_, "wifi", 0, 0, {}).has_value());
            ASSERT_TRUE(control.grant_resource(creds.owner, incarnation_, "bluetooth", 0, 0, {}).has_value());
            ASSERT_TRUE(control.start_session(creds.owner, incarnation_, "wireless", {8}).has_value());
        } else {
            ASSERT_TRUE(control.start_session(creds.owner, incarnation_, "wired", {7}).has_value());
        }
        const auto grant = control.grant_resource(creds.owner, incarnation_, "screen", 0, 0, {});
        ASSERT_TRUE(grant.has_value());
        screen_grant_ = grant.value();

        const aa::trust::PhoneIdentity phone{"managed-input"};
        trust_.set(phone, aa::trust::Decision::approved);
        ASSERT_TRUE(session_->configure(wiredtest::golden_services()));
        ASSERT_TRUE(session_->register_av_sink(p::ChannelRole::video, outlet_));
        session_->attach_transport(&transport_);
        auto owned = std::make_unique<wiredtest::FakeHandshakeCipher>();
        auto* cipher = owned.get();
        session_->attach_cipher(std::move(owned));
        ASSERT_TRUE(session_->apply(aa::session::Event::start_discovery));
        ASSERT_TRUE(session_->phone_discovered(phone));
        ASSERT_TRUE(session_->apply(aa::session::Event::transport_ready));
        wiredtest::walk_auth(*session_, transport_);
        ASSERT_TRUE(session_->authenticated());
        ASSERT_TRUE(session_->announce_services());
        const auto receive = [&](std::vector<std::byte> payload) {
            auto frames = tr::encode_message({99, tr::MessageKind::specific, std::move(payload)},
                                             tr::Encryption::encrypted, cipher);
            ASSERT_TRUE(frames);
            for (auto& frame : frames.value()) transport_.push_inbound(std::move(frame));
            ASSERT_TRUE(session_->poll_transport());
        };
        ASSERT_NO_FATAL_FAILURE(receive(p::encode(p::AvSinkSetup{p::AvSinkCodec::h264}).value()));
        ASSERT_NO_FATAL_FAILURE(receive(p::encode(p::AvSinkStart{-7, 0}).value()));
        ASSERT_TRUE(session_->apply(aa::session::Event::negotiation_succeeded));

        queue.set_visible(false);
        input_thread_ = std::thread([this] {
            while (running_.load()) {
                aa::tools::run_managed_wired_input_iteration(
                    *worker_input_, queue, running_, endpoint_live_, retired_epoch_, {},
                    [this](const aa::tools::ScreenInputGate& snap) { pause_point(snap); });
            }
        });
    }

    // One supervisor turn followed by one worker session turn.
    void turn() {
        (void)broker.poll(*vserver_);
        aa::wireless_receiver::sync_managed_video_broker(broker, control, true);
        if (!control.screen_gate_open() || !broker.has_connection()) {
            if (outlet_.attached()) outlet_.clear_producer();
            installed_ = 0;
        } else if (broker.generation() != installed_ || !outlet_.attached()) {
            auto borrowed = broker.borrow();
            ASSERT_TRUE(borrowed.has_value());
            outlet_.install(std::move(borrowed.value()));
            installed_ = broker.generation();
        }
        ASSERT_TRUE(aa::tools::sync_wired_screen(handoff_[0], control.screen_generation(),
                                                 generation_sent_, control.screen_open_token()));
        while (true) {
            auto event = aa::tools::receive_video_handoff(handoff_[1], Milliseconds{0});
            if (!event) break;
            ASSERT_EQ(event.value().kind, aa::tools::VideoHandoffKind::screen);
            worker_generation_ = event.value().screen_generation;
            worker_token_ = event.value().screen_open_token;
        }
        ASSERT_TRUE(gate.service(worker_generation_, *session_, outlet_, [&](bool visible) {
            if (visible && before_open) std::exchange(before_open, {})();
            (void)queue.set_gate(visible, worker_token_);
        }));
        if (gate.closed_at(worker_generation_) && !outlet_.attached() && input_retired()) {
            control.report_screen_receiver_retired(worker_generation_);
        }
    }
    template <class Predicate> [[nodiscard]] bool turn_until(Predicate done) {
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds{3};
        while (std::chrono::steady_clock::now() < until) {
            turn();
            if (testing::Test::HasFatalFailure()) return false;
            if (done()) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds{2});
        }
        return false;
    }
    [[nodiscard]] bool input_retired() const {
        return !endpoint_live_.load(std::memory_order_acquire) &&
               retired_epoch_.load(std::memory_order_acquire) >= queue.snapshot().epoch;
    }
    [[nodiscard]] bool close_gate() {
        return turn_until([&] { return !gate.visible() && input_retired(); });
    }
    [[nodiscard]] aa::core::Result<aa::ipc::VideoConsumer> connect_ui() {
        return connect_ui_and_poll(vsock, *vserver_, broker);
    }
    [[nodiscard]] bool confirm_retired(std::uint64_t attachment) {
        return control.confirm_screen_retired(creds.owner, incarnation_, screen_grant_, attachment)
            .has_value();
    }
    [[nodiscard]] std::string resource(const std::string& key) {
        return control.get_resources(creds.owner).value().at(key);
    }
    // The only way a UI learns the token: GetResources, as a decimal string.
    [[nodiscard]] std::uint64_t token() { return std::stoull(resource("screen.open_token")); }

    // Connections are admitted in arrival order, so when `sender`'s key comes out
    // first, everything queued before it was refused rather than still pending.
    void expect_first_forwarded(InputSender& sender, std::int32_t keycode) {
        // The listener holds two pending connections; retry while stale ones drain.
        ASSERT_TRUE(turn_until([&] { return sender.send(KeyEvent{keycode, true}).has_value(); }));
        std::optional<aa::ipc::InputEvent> event;
        ASSERT_TRUE(turn_until([&] { return (event = queue.pop()).has_value(); }));
        ASSERT_TRUE(std::holds_alternative<KeyEvent>(*event));
        EXPECT_EQ(std::get<KeyEvent>(*event).keycode, keycode);
        EXPECT_TRUE(session_->submit_input(*event).has_value());
        EXPECT_FALSE(queue.pop().has_value());
    }

    // Hold the input thread right after it snapshots an open gate.
    [[nodiscard]] bool pause_input_thread() {
        std::unique_lock lock(pause_mutex_);
        pause_armed_ = true;
        return pause_cv_.wait_for(lock, std::chrono::seconds{2}, [&] { return paused_; });
    }
    void release_input_thread() {
        {
            std::lock_guard lock(pause_mutex_);
            pause_armed_ = false;
            paused_ = false;
        }
        pause_cv_.notify_all();
    }

    const aa::ipc::VideoSocketPath vsock;
    const aa::ipc::InputSocketPath isock;

private:
    void pause_point(const aa::tools::ScreenInputGate& snap) {
        std::unique_lock lock(pause_mutex_);
        if (!pause_armed_ || !snap.admits_bound_input()) return;
        pause_armed_ = false;
        paused_ = true;
        pause_cv_.notify_all();
        pause_cv_.wait(lock, [&] { return !paused_; });
    }

    std::uint64_t incarnation_;
    ManagedScreenTestEvents events;
    ManagedScreenTestIds ids;
    ManagedScreenTestPhones phones;

public:
    ManagedScreenTestCreds creds;
    aa::ipc::ControlService control;
    aa::wireless_receiver::ManagedVideoBroker broker;
    aa::tools::ScreenGate gate{true};
    aa::tools::ScreenInputQueue queue;
    std::function<void()> before_open;

private:
    std::uint64_t screen_grant_{};
    std::optional<aa::ipc::VideoServer> vserver_;
    std::optional<aa::ipc::InputServer> supervisor_input_;
    std::optional<aa::ipc::InputServer> worker_input_;
    int handoff_[2]{-1, -1};
    std::uint64_t generation_sent_{1};
    std::uint64_t worker_generation_{1};
    std::uint64_t worker_token_{};
    std::uint64_t installed_{};
    aa::session::test::MapTrustStore trust_;
    aa::session::test::ManualClock clock_;
    wiredtest::CaptureSink capture_;
    aa::diagnostics::Diagnostics diagnostics_{capture_};
    wiredtest::ScriptedTransport transport_;
    VideoOutlet outlet_{[](const std::string&) {}};
    aa::app::WiredSessionConfig config_;
    std::optional<aa::app::WiredSession> session_;
    std::mutex pause_mutex_;
    std::condition_variable pause_cv_;
    bool pause_armed_{false};
    bool paused_{false};
    std::atomic<bool> running_{true};
    std::atomic<bool> endpoint_live_{false};
    std::atomic<std::uint64_t> retired_epoch_{0};
    std::thread input_thread_;
};

InputSender bound_sender(const ManagedInputRig& rig, std::uint64_t token) {
    InputSender sender;
    sender.attach(rig.isock, aa::ipc::current_uid(), token);
    return sender;
}

} // namespace

TEST_P(ScreenGateReplay, ManagedReplacementRetiresLiveInputSocketAndAcceptsNewSender) {
    ShortSocketDir dir;
    ManagedInputRig rig{dir, 303, GetParam()};
    ASSERT_NO_FATAL_FAILURE(rig.start());
    EXPECT_EQ(rig.token(), 0ULL);
    auto ui1 = rig.connect_ui();
    ASSERT_TRUE(ui1.has_value());
    ASSERT_TRUE(rig.turn_until([&] { return rig.gate.visible(); }));
    const auto token1 = rig.token();
    ASSERT_NE(token1, 0ULL);
    auto input1 = bound_sender(rig, token1);
    ASSERT_NO_FATAL_FAILURE(rig.expect_first_forwarded(input1, 66));

    // UI 1 loses only video.sock: its live input socket is retired with it.
    ui1.value().close();
    ASSERT_TRUE(rig.close_gate());
    EXPECT_EQ(rig.control.screen_retiring_attachment(), 1ULL);
    EXPECT_EQ(rig.token(), 0ULL);

    // UI 1's sender and one that binds nothing both reconnect right before the
    // gate opens for UI 2. Neither survives into it.
    InputSender unbound = bound_sender(rig, 0);
    bool fired = false;
    rig.before_open = [&] {
        (void)input1.send(KeyEvent{66, false}); // a retired descriptor may swallow one
        EXPECT_TRUE(input1.send(KeyEvent{68, true}).has_value());
        EXPECT_TRUE(unbound.send(KeyEvent{69, true}).has_value());
        fired = true;
    };
    ASSERT_TRUE(rig.confirm_retired(1));
    auto ui2 = rig.connect_ui();
    ASSERT_TRUE(ui2.has_value());
    ASSERT_TRUE(rig.turn_until([&] { return rig.gate.visible(); }));
    ASSERT_TRUE(fired);
    const auto token2 = rig.token();
    EXPECT_NE(token2, 0ULL);
    EXPECT_NE(token2, token1);
    auto input2 = bound_sender(rig, token2);
    rig.expect_first_forwarded(input2, 67);
}

TEST(ScreenGateWired, PausedInputThreadAdmitsNothingAcrossReplacement) {
    ShortSocketDir dir;
    ManagedInputRig rig{dir, 404};
    ASSERT_NO_FATAL_FAILURE(rig.start());
    auto ui1 = rig.connect_ui();
    ASSERT_TRUE(ui1.has_value());
    ASSERT_TRUE(rig.turn_until([&] { return rig.gate.visible(); }));
    auto input1 = bound_sender(rig, rig.token());

    // The input thread holds UI 1's open snapshot while UI 1 is replaced.
    ASSERT_TRUE(rig.pause_input_thread());
    ui1.value().close();
    ASSERT_TRUE(rig.turn_until([&] { return !rig.gate.visible(); }));
    rig.control.report_screen_receiver_retired(rig.control.screen_generation());
    ASSERT_TRUE(input1.send(KeyEvent{66, false}).has_value());
    ASSERT_TRUE(rig.confirm_retired(1));
    auto ui2 = rig.connect_ui();
    ASSERT_TRUE(ui2.has_value());
    ASSERT_TRUE(rig.turn_until([&] { return rig.gate.visible(); }));
    rig.release_input_thread();

    auto input2 = bound_sender(rig, rig.token());
    rig.expect_first_forwarded(input2, 67);
}

TEST(ScreenGateWired, HideShowOnTheSameAttachmentNeedsTheNewToken) {
    ShortSocketDir dir;
    ManagedInputRig rig{dir, 505};
    ASSERT_NO_FATAL_FAILURE(rig.start());
    auto ui = rig.connect_ui();
    ASSERT_TRUE(ui.has_value());
    ASSERT_TRUE(rig.turn_until([&] { return rig.gate.visible(); }));
    const auto token1 = rig.token();
    auto input = bound_sender(rig, token1);
    ASSERT_NO_FATAL_FAILURE(rig.expect_first_forwarded(input, 66));

    ASSERT_TRUE(rig.control.set_screen_visible(rig.creds.owner, false).has_value());
    EXPECT_EQ(rig.token(), 0ULL);
    ASSERT_TRUE(rig.close_gate());
    EXPECT_EQ(rig.control.screen_retiring_attachment(), 0ULL);

    bool fired = false;
    rig.before_open = [&] {
        (void)input.send(KeyEvent{66, false});
        EXPECT_TRUE(input.send(KeyEvent{68, true}).has_value());
        fired = true;
    };
    ASSERT_TRUE(rig.control.set_screen_visible(rig.creds.owner, true).has_value());
    const auto token2 = rig.token();
    EXPECT_NE(token2, 0ULL);
    EXPECT_NE(token2, token1);
    EXPECT_EQ(rig.resource("screen.attachment"), "1");
    ASSERT_TRUE(rig.turn_until([&] { return rig.gate.visible(); }));
    ASSERT_TRUE(fired);

    input.attach(rig.isock, aa::ipc::current_uid(), token2);
    rig.expect_first_forwarded(input, 67);
}

TEST(ScreenGateWired, WaitingReplacementCannotBindBeforeItsGateOpens) {
    ShortSocketDir dir;
    ManagedInputRig rig{dir, 606};
    ASSERT_NO_FATAL_FAILURE(rig.start());
    auto a = rig.connect_ui();
    ASSERT_TRUE(a.has_value());
    ASSERT_TRUE(rig.turn_until([&] { return rig.gate.visible(); }));
    const auto a_token = rig.token();
    auto a_input = bound_sender(rig, a_token);
    ASSERT_NO_FATAL_FAILURE(rig.expect_first_forwarded(a_input, 66));

    // B completes its AAL1 handshake while A is alive, and waits for A's retirement.
    auto b = rig.connect_ui();
    ASSERT_TRUE(b.has_value());
    ASSERT_TRUE(rig.close_gate());
    ASSERT_TRUE(rig.broker.has_waiting_connection());
    ASSERT_EQ(rig.broker.waiting_attachment(), 2ULL);
    EXPECT_EQ(rig.resource("screen.gate"), "closed");
    EXPECT_EQ(rig.token(), 0ULL);

    // All B can know now is its attachment number and A's token. Both binds are
    // queued (they fill the listener's backlog) before the gate opens.
    auto guessed = bound_sender(rig, rig.broker.waiting_attachment());
    auto borrowed = bound_sender(rig, a_token);
    ASSERT_TRUE(guessed.send(KeyEvent{68, true}).has_value());
    ASSERT_TRUE(borrowed.send(KeyEvent{68, true}).has_value());
    ASSERT_TRUE(rig.confirm_retired(1));
    ASSERT_TRUE(rig.turn_until([&] { return rig.gate.visible(); }));
    EXPECT_EQ(rig.broker.active_attachment(), 2ULL);

    auto b_input = bound_sender(rig, rig.token());
    rig.expect_first_forwarded(b_input, 67);
}

TEST(ScreenGateWired, SenderKeptAcrossReceiverRestartNeedsTheNewToken) {
    ShortSocketDir dir;
    InputSender kept;
    std::uint64_t old_token = 0;
    {
        ManagedInputRig first{dir, 701};
        ASSERT_NO_FATAL_FAILURE(first.start());
        auto ui = first.connect_ui();
        ASSERT_TRUE(ui.has_value());
        ASSERT_TRUE(first.turn_until([&] { return first.gate.visible(); }));
        old_token = first.token();
        kept.attach(first.isock, aa::ipc::current_uid(), old_token);
        ASSERT_NO_FATAL_FAILURE(first.expect_first_forwarded(kept, 66));
    }
    // Same paths, same attachment number and gate generation, new incarnation.
    ManagedInputRig second{dir, 702};
    ASSERT_NO_FATAL_FAILURE(second.start());
    auto ui = second.connect_ui();
    ASSERT_TRUE(ui.has_value());
    ASSERT_TRUE(second.turn_until([&] { return second.gate.visible(); }));
    EXPECT_EQ(second.broker.active_attachment(), 1ULL);
    const auto new_token = second.token();
    EXPECT_NE(new_token, old_token);
    // The kept sender reconnects by itself and re-binds its cached token.
    ASSERT_TRUE(kept.send(KeyEvent{68, true}).has_value());
    auto fresh = bound_sender(second, new_token);
    ASSERT_NO_FATAL_FAILURE(second.expect_first_forwarded(fresh, 67));
}

TEST(ScreenGateWired, FailedTokenGenerationKeepsInputClosedUntilTheNextOpen) {
    ShortSocketDir dir;
    ManagedInputRig rig{dir, 808};
    ASSERT_NO_FATAL_FAILURE(rig.start());
    rig.control.set_screen_token_source_for_test([] { return std::uint64_t{0}; });
    auto ui = rig.connect_ui();
    ASSERT_TRUE(ui.has_value());
    ASSERT_TRUE(rig.turn_until([&] { return rig.gate.visible(); }));
    EXPECT_EQ(rig.token(), 0ULL);
    auto unbound = bound_sender(rig, 0);
    auto guessed = bound_sender(rig, 1);
    ASSERT_TRUE(unbound.send(KeyEvent{68, true}).has_value());
    ASSERT_TRUE(guessed.send(KeyEvent{68, true}).has_value());

    rig.control.set_screen_token_source_for_test({});
    ASSERT_TRUE(rig.control.set_screen_visible(rig.creds.owner, false).has_value());
    ASSERT_TRUE(rig.close_gate());
    EXPECT_FALSE(rig.queue.pop().has_value());
    ASSERT_TRUE(rig.control.set_screen_visible(rig.creds.owner, true).has_value());
    ASSERT_TRUE(rig.turn_until([&] { return rig.gate.visible(); }));
    auto input = bound_sender(rig, rig.token());
    rig.expect_first_forwarded(input, 67);
}

struct RawInputClient final {
    int fd{-1};
    ~RawInputClient() {
        if (fd >= 0) ::close(fd);
    }
    RawInputClient() = default;
    RawInputClient(const RawInputClient&) = delete;
    RawInputClient& operator=(const RawInputClient&) = delete;
    RawInputClient(RawInputClient&& other) noexcept : fd(std::exchange(other.fd, -1)) {}

    static RawInputClient connect(const aa::ipc::InputSocketPath& path) {
        RawInputClient client;
        client.fd = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
        if (client.fd < 0) return client;
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        std::strncpy(addr.sun_path, path.value.c_str(), sizeof(addr.sun_path) - 1);
        if (::connect(client.fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
            ::close(client.fd);
            client.fd = -1;
        }
        return client;
    }
    [[nodiscard]] bool send_bytes(const void* data, std::size_t size) const {
        return fd >= 0 && ::send(fd, data, size, MSG_NOSIGNAL) == static_cast<ssize_t>(size);
    }
    [[nodiscard]] bool send_bind(std::uint64_t token) const {
        std::array<std::uint8_t, aa::ipc::kInputRecordBytes> record{};
        aa::ipc::encode_input_bind_record(record, token);
        return send_bytes(record.data(), record.size());
    }
    [[nodiscard]] bool send_key(std::int32_t keycode, bool pressed = true) const {
        std::array<std::uint8_t, aa::ipc::kInputRecordBytes> record{};
        aa::ipc::encode_input_record(record, KeyEvent{keycode, pressed});
        return send_bytes(record.data(), record.size());
    }
    [[nodiscard]] bool wait_closed(int timeout_ms = 1000) const {
        if (fd < 0) return false;
        pollfd pfd{fd, POLLIN | POLLRDHUP, 0};
        const int ready = ::poll(&pfd, 1, timeout_ms);
        if (ready <= 0) return false;
        if ((pfd.revents & (POLLHUP | POLLRDHUP | POLLERR)) != 0) return true;
        std::uint8_t byte{};
        const ssize_t n = ::recv(fd, &byte, sizeof(byte), MSG_DONTWAIT);
        return n == 0 || (n < 0 && errno == ECONNRESET);
    }
};

void expect_fresh_wired_bind_forwards(aa::ipc::InputServer& server,
                                      aa::tools::ScreenInputQueue& queue,
                                      const aa::ipc::InputSocketPath& isock,
                                      std::uint64_t token,
                                      std::int32_t keycode) {
    auto fresh = RawInputClient::connect(isock);
    ASSERT_GE(fresh.fd, 0);
    ASSERT_TRUE(fresh.send_bind(token));
    ASSERT_TRUE(fresh.send_key(keycode, true));
    ASSERT_EQ(::shutdown(fresh.fd, SHUT_WR), 0);

    std::atomic<bool> running{true};
    std::atomic<bool> endpoint_live{false};
    std::atomic<std::uint64_t> retired_epoch{0};
    bool accepted = false;
    const auto t0 = std::chrono::steady_clock::time_point{std::chrono::milliseconds{1000}};
    aa::tools::run_managed_wired_input_iteration(
        server, queue, running, endpoint_live, retired_epoch,
        [&] { accepted = true; }, {}, [t0] { return t0; });
    EXPECT_TRUE(accepted);
    const auto event = queue.pop();
    ASSERT_TRUE(event.has_value());
    ASSERT_TRUE(std::holds_alternative<KeyEvent>(*event));
    EXPECT_EQ(std::get<KeyEvent>(*event).keycode, keycode);
    EXPECT_TRUE(std::get<KeyEvent>(*event).pressed);
    // Closing the sender mid-press synthesizes a matching release.
    const auto release = queue.pop();
    ASSERT_TRUE(release.has_value());
    ASSERT_TRUE(std::holds_alternative<KeyEvent>(*release));
    EXPECT_EQ(std::get<KeyEvent>(*release).keycode, keycode);
    EXPECT_FALSE(std::get<KeyEvent>(*release).pressed);
    EXPECT_FALSE(queue.pop().has_value());
}

TEST(ScreenGateWired, IdleBindExpiresWithoutForwarding) {
    ShortSocketDir dir;
    const aa::ipc::InputSocketPath isock{(dir.dir / "i.sock").string()};
    auto server = aa::ipc::InputServer::listen(isock, {aa::ipc::current_uid()});
    ASSERT_TRUE(server.has_value());
    constexpr std::uint64_t kToken = 0x1122334455667788ULL;
    aa::tools::ScreenInputQueue queue;
    (void)queue.set_gate(true, kToken);

    auto idle = RawInputClient::connect(isock);
    ASSERT_GE(idle.fd, 0);

    std::atomic<bool> running{true};
    std::atomic<bool> endpoint_live{false};
    std::atomic<std::uint64_t> retired_epoch{0};
    bool accepted = false;
    int clock_step = 0;
    const auto t0 = std::chrono::steady_clock::time_point{std::chrono::milliseconds{1000}};
    const auto controlled_clock = [&] {
        switch (clock_step++) {
            case 0: return t0;
            case 1: return t0 + aa::tools::kInputBindTimeout - std::chrono::milliseconds{1};
            default: return t0 + aa::tools::kInputBindTimeout;
        }
    };
    aa::tools::run_managed_wired_input_iteration(
        server.value(), queue, running, endpoint_live, retired_epoch,
        [&] { accepted = true; }, {}, controlled_clock);

    EXPECT_FALSE(accepted);
    EXPECT_GE(clock_step, 3);
    EXPECT_TRUE(idle.wait_closed());
    EXPECT_FALSE(queue.pop().has_value());
    ASSERT_NO_FATAL_FAILURE(
        expect_fresh_wired_bind_forwards(server.value(), queue, isock, kToken, 67));
}

TEST(ScreenGateWired, LateValidBindAfterDeadlineIsRejected) {
    ShortSocketDir dir;
    const aa::ipc::InputSocketPath isock{(dir.dir / "i.sock").string()};
    auto server = aa::ipc::InputServer::listen(isock, {aa::ipc::current_uid()});
    ASSERT_TRUE(server.has_value());
    constexpr std::uint64_t kToken = 0x2233445566778899ULL;
    aa::tools::ScreenInputQueue queue;
    (void)queue.set_gate(true, kToken);

    auto late = RawInputClient::connect(isock);
    ASSERT_GE(late.fd, 0);
    ASSERT_TRUE(late.send_bind(kToken));
    ASSERT_TRUE(late.send_key(68, true));

    std::atomic<bool> running{true};
    std::atomic<bool> endpoint_live{false};
    std::atomic<std::uint64_t> retired_epoch{0};
    bool accepted = false;
    int clock_step = 0;
    const auto t0 = std::chrono::steady_clock::time_point{std::chrono::milliseconds{1000}};
    const auto controlled_clock = [&] {
        switch (clock_step++) {
            case 0: return t0;
            case 1: return t0 + aa::tools::kInputBindTimeout - std::chrono::milliseconds{1};
            default: return t0 + aa::tools::kInputBindTimeout;
        }
    };
    aa::tools::run_managed_wired_input_iteration(
        server.value(), queue, running, endpoint_live, retired_epoch,
        [&] { accepted = true; }, {}, controlled_clock);

    EXPECT_FALSE(accepted);
    EXPECT_GE(clock_step, 3);
    EXPECT_TRUE(late.wait_closed());
    EXPECT_FALSE(queue.pop().has_value());
    ASSERT_NO_FATAL_FAILURE(
        expect_fresh_wired_bind_forwards(server.value(), queue, isock, kToken, 67));
}

TEST(ScreenGateWired, MalformedFirstRecordClosesWithoutForwarding) {
    ShortSocketDir dir;
    const aa::ipc::InputSocketPath isock{(dir.dir / "i.sock").string()};
    auto server = aa::ipc::InputServer::listen(isock, {aa::ipc::current_uid()});
    ASSERT_TRUE(server.has_value());
    constexpr std::uint64_t kToken = 0x33445566778899AAULL;
    aa::tools::ScreenInputQueue queue;
    (void)queue.set_gate(true, kToken);

    auto malformed = RawInputClient::connect(isock);
    ASSERT_GE(malformed.fd, 0);
    const std::array<std::uint8_t, 4> garbage{0xDE, 0xAD, 0xBE, 0xEF};
    ASSERT_TRUE(malformed.send_bytes(garbage.data(), garbage.size()));
    ASSERT_TRUE(malformed.send_key(68, true));

    std::atomic<bool> running{true};
    std::atomic<bool> endpoint_live{false};
    std::atomic<std::uint64_t> retired_epoch{0};
    bool accepted = false;
    const auto t0 = std::chrono::steady_clock::time_point{std::chrono::milliseconds{1000}};
    aa::tools::run_managed_wired_input_iteration(
        server.value(), queue, running, endpoint_live, retired_epoch,
        [&] { accepted = true; }, {}, [t0] { return t0; });

    EXPECT_FALSE(accepted);
    EXPECT_TRUE(malformed.wait_closed());
    EXPECT_FALSE(queue.pop().has_value());
    ASSERT_NO_FATAL_FAILURE(
        expect_fresh_wired_bind_forwards(server.value(), queue, isock, kToken, 67));
}

TEST(ScreenGate, InputQueueKeepsFingerUpAfterMoveFloodAndCountsDrops) {
    using aa::ipc::InputEvent;
    using aa::ipc::TouchAction;
    using aa::ipc::TouchEvent;

    aa::tools::ScreenInputQueue queue;
    const InputEvent down{TouchEvent{10, 20, TouchAction::down}};
    queue.push(down);
    ASSERT_EQ(queue.pop(), std::optional<InputEvent>{down});

    // Forwarding stalls while 100 moves flood the 64-slot queue, then finger-up arrives.
    for (std::uint32_t i = 1; i <= 100; ++i) {
        queue.push(InputEvent{TouchEvent{10 + i, 20 + i, TouchAction::move}});
    }
    const InputEvent up{TouchEvent{110, 120, TouchAction::up}};
    queue.push(up);

    std::vector<InputEvent> drained;
    while (auto ev = queue.pop()) {
        drained.push_back(*ev);
    }
    ASSERT_EQ(drained.size(), 64u);
    EXPECT_EQ(drained.back(), up);

    // Remaining moves stay in strictly increasing arrival order and keep the latest position.
    std::uint32_t prev_x = 0;
    for (std::size_t i = 0; i + 1 < drained.size(); ++i) {
        const auto* touch = std::get_if<TouchEvent>(&drained[i]);
        ASSERT_NE(touch, nullptr);
        EXPECT_EQ(touch->action, TouchAction::move);
        EXPECT_GT(touch->x, prev_x);
        prev_x = touch->x;
    }
    EXPECT_EQ(prev_x, 110u);

    // 100 moves + 1 up pushed after down was popped; 64 drained => 37 drops counted.
    EXPECT_EQ(queue.set_gate(false, 0), 37u);
}

TEST(ScreenGate, InputQueueKeepsKeyUpAfterMoveFloodAndPressOverflow) {
    using aa::ipc::InputEvent;
    using aa::ipc::KeyEvent;
    using aa::ipc::TouchAction;
    using aa::ipc::TouchEvent;

    // Part A: key-down followed by a move flood and key-up.
    {
        aa::tools::ScreenInputQueue queue;
        const InputEvent key_down{KeyEvent{23, true}};
        const InputEvent key_up{KeyEvent{23, false}};
        queue.push(key_down);
        for (std::uint32_t i = 1; i <= 80; ++i) {
            queue.push(InputEvent{TouchEvent{i, i, TouchAction::move}});
        }
        queue.push(key_up);

        std::vector<InputEvent> drained;
        while (auto ev = queue.pop()) {
            drained.push_back(*ev);
        }
        ASSERT_EQ(drained.size(), 64u);
        EXPECT_EQ(drained.front(), key_down);
        EXPECT_EQ(drained.back(), key_up);
        EXPECT_EQ(queue.set_gate(false, 0), 18u);
    }

    // Part B: 16 simultaneous key presses (bounded held set) + move flood + all 16 releases.
    // Every accepted press must have its matching release delivered in order.
    {
        aa::tools::ScreenInputQueue queue;
        constexpr int kKeys = 16;
        for (int k = 0; k < kKeys; ++k) {
            queue.push(InputEvent{KeyEvent{100 + k, true}});
        }
        for (std::uint32_t i = 1; i <= 60; ++i) {
            queue.push(InputEvent{TouchEvent{i, i, TouchAction::move}});
        }
        for (int k = 0; k < kKeys; ++k) {
            queue.push(InputEvent{KeyEvent{100 + k, false}});
        }

        std::vector<InputEvent> drained;
        while (auto ev = queue.pop()) {
            drained.push_back(*ev);
        }
        EXPECT_LE(drained.size(), 64u);

        std::vector<std::int32_t> pressed_order;
        std::vector<std::int32_t> released_order;
        for (const auto& ev : drained) {
            if (const auto* key = std::get_if<KeyEvent>(&ev)) {
                if (key->pressed) {
                    pressed_order.push_back(key->keycode);
                } else {
                    released_order.push_back(key->keycode);
                }
            }
        }
        ASSERT_EQ(pressed_order.size(), static_cast<std::size_t>(kKeys));
        EXPECT_EQ(pressed_order, released_order);
        EXPECT_EQ(queue.set_gate(false, 0),
                  static_cast<std::uint64_t>(2 * kKeys + 60 - drained.size()));
    }
}

TEST(ScreenGate, InputQueueUnreleasedKeysNeverBlockTapsOrRepeats) {
    using aa::ipc::InputEvent;
    using aa::ipc::KeyEvent;
    using aa::ipc::TouchAction;
    using aa::ipc::TouchEvent;

    // 63 distinct key presses without releases, then 1,000 taps: all delivered.
    {
        aa::tools::ScreenInputQueue queue;
        for (int k = 0; k < 63; ++k) {
            const InputEvent press{KeyEvent{200 + k, true}};
            queue.push(press);
            if (k >= 16) {
                const InputEvent evicted{KeyEvent{200 + k - 16, false}};
                ASSERT_EQ(queue.pop(), std::optional<InputEvent>{evicted});
            }
            ASSERT_EQ(queue.pop(), std::optional<InputEvent>{press});
        }
        for (std::uint32_t t = 0; t < 1000; ++t) {
            const InputEvent down{TouchEvent{t, t, TouchAction::down}};
            const InputEvent up{TouchEvent{t, t, TouchAction::up}};
            queue.push(down);
            queue.push(up);
            ASSERT_EQ(queue.pop(), std::optional<InputEvent>{down});
            ASSERT_EQ(queue.pop(), std::optional<InputEvent>{up});
        }
        EXPECT_EQ(queue.dropped(), 0u);
    }

    // 100 repeats of one key: all delivered without leaking reservation slots.
    {
        aa::tools::ScreenInputQueue queue;
        const InputEvent repeat{KeyEvent{42, true}};
        for (int i = 0; i < 100; ++i) {
            queue.push(repeat);
            ASSERT_EQ(queue.pop(), std::optional<InputEvent>{repeat});
        }
        const InputEvent up{KeyEvent{42, false}};
        queue.push(up);
        ASSERT_EQ(queue.pop(), std::optional<InputEvent>{up});
        EXPECT_EQ(queue.dropped(), 0u);
    }

    // Keys flooding the queue cannot consume touch's reserved slots.
    {
        aa::tools::ScreenInputQueue queue;
        for (int k = 0; k < 64; ++k) {
            queue.push(InputEvent{KeyEvent{300 + k, true}});
        }
        const InputEvent down{TouchEvent{10, 20, TouchAction::down}};
        const InputEvent up{TouchEvent{10, 20, TouchAction::up}};
        queue.push(down);
        queue.push(up);

        std::vector<InputEvent> drained;
        while (auto ev = queue.pop()) {
            drained.push_back(*ev);
        }
        ASSERT_GE(drained.size(), 2u);
        EXPECT_LE(drained.size(), 64u);
        EXPECT_EQ(drained[drained.size() - 2], down);
        EXPECT_EQ(drained[drained.size() - 1], up);
    }
}

TEST(ScreenGate, InputQueueDisconnectReleasesHeldTouchAndKeys) {
    using aa::ipc::InputEvent;
    using aa::ipc::KeyEvent;
    using aa::ipc::TouchAction;
    using aa::ipc::TouchEvent;

    ShortSocketDir dir;
    const aa::ipc::InputSocketPath isock{(dir.dir / "i.sock").string()};
    auto server = aa::ipc::InputServer::listen(isock, {aa::ipc::current_uid()});
    ASSERT_TRUE(server.has_value());
    constexpr std::uint64_t kToken = 0xCAFEBABE11223344ULL;
    aa::tools::ScreenInputQueue queue;
    (void)queue.set_gate(true, kToken);

    auto client = RawInputClient::connect(isock);
    ASSERT_GE(client.fd, 0);
    ASSERT_TRUE(client.send_bind(kToken));
    std::array<std::uint8_t, aa::ipc::kInputRecordBytes> rec{};
    aa::ipc::encode_input_record(rec, InputEvent{TouchEvent{12, 34, TouchAction::down}});
    ASSERT_TRUE(client.send_bytes(rec.data(), rec.size()));
    aa::ipc::encode_input_record(rec, InputEvent{TouchEvent{56, 78, TouchAction::move}});
    ASSERT_TRUE(client.send_bytes(rec.data(), rec.size()));
    ASSERT_TRUE(client.send_key(66, true));
    // Disconnect mid-press without sending touch-up or key-up.
    ::close(client.fd);
    client.fd = -1;

    std::atomic<bool> running{true};
    std::atomic<bool> endpoint_live{false};
    std::atomic<std::uint64_t> retired_epoch{0};
    aa::tools::run_managed_wired_input_iteration(
        server.value(), queue, running, endpoint_live, retired_epoch);

    std::vector<InputEvent> drained;
    while (auto ev = queue.pop()) {
        drained.push_back(*ev);
    }
    const std::vector<InputEvent> expected{
        InputEvent{TouchEvent{12, 34, TouchAction::down}},
        InputEvent{TouchEvent{56, 78, TouchAction::move}},
        InputEvent{KeyEvent{66, true}},
        InputEvent{TouchEvent{56, 78, TouchAction::up}},
        InputEvent{KeyEvent{66, false}},
    };
    EXPECT_EQ(drained, expected);
}

TEST(ScreenGate, InputQueueHideReturnsDeliveredReleasesBeforeNativeFocus) {
    using aa::ipc::InputEvent;
    using aa::ipc::KeyEvent;
    using aa::ipc::TouchAction;
    using aa::ipc::TouchEvent;

    aa::tools::ScreenInputQueue queue;
    const InputEvent down{TouchEvent{10, 20, TouchAction::down}};
    const InputEvent move{TouchEvent{30, 40, TouchAction::move}};
    const InputEvent key_down{KeyEvent{23, true}};
    queue.push(down);
    queue.push(move);
    queue.push(key_down);
    // Simulate all three already delivered to the phone.
    ASSERT_EQ(queue.pop(), std::optional<InputEvent>{down});
    ASSERT_EQ(queue.pop(), std::optional<InputEvent>{move});
    ASSERT_EQ(queue.pop(), std::optional<InputEvent>{key_down});

    // Finger-up is still queued when the screen hides.
    queue.push(InputEvent{TouchEvent{30, 40, TouchAction::up}});

    std::vector<InputEvent> releases;
    EXPECT_EQ(queue.set_gate(false, 0, &releases), 1u);
    const std::vector<InputEvent> expected{
        InputEvent{TouchEvent{30, 40, TouchAction::up}},
        InputEvent{KeyEvent{23, false}},
    };
    EXPECT_EQ(releases, expected);

    // If a touch was already released before hide, no duplicate release is synthesized.
    (void)queue.set_gate(true, 0);
    queue.push(down);
    queue.push(InputEvent{TouchEvent{10, 20, TouchAction::up}});
    ASSERT_TRUE(queue.pop().has_value());
    ASSERT_TRUE(queue.pop().has_value());
    releases.clear();
    (void)queue.set_gate(false, 0, &releases);
    EXPECT_TRUE(releases.empty());
}

TEST(ScreenGate, InputQueueRefusedTouchDownDropsSubsequentMovesUntilUp) {
    using aa::ipc::InputEvent;
    using aa::ipc::TouchAction;
    using aa::ipc::TouchEvent;

    aa::tools::ScreenInputQueue queue;
    // Fill all 64 slots with 32 completed taps (non-moves).
    for (std::uint32_t i = 0; i < 32; ++i) {
        queue.push(InputEvent{TouchEvent{i, i, TouchAction::down}});
        queue.push(InputEvent{TouchEvent{i, i, TouchAction::up}});
    }
    EXPECT_EQ(queue.dropped(), 0u);

    // Next touch-down is refused because all 64 slots hold non-moves.
    queue.push(InputEvent{TouchEvent{100, 100, TouchAction::down}});
    EXPECT_EQ(queue.dropped(), 1u);

    // Even after the consumer drains space, moves belonging to the refused touch
    // are dropped and counted until its matching up arrives.
    for (int i = 0; i < 4; ++i) {
        ASSERT_TRUE(queue.pop().has_value());
    }
    for (std::uint32_t i = 1; i <= 5; ++i) {
        queue.push(InputEvent{TouchEvent{100 + i, 100 + i, TouchAction::move}});
    }
    queue.push(InputEvent{TouchEvent{106, 106, TouchAction::up}});
    EXPECT_EQ(queue.dropped(), 7u);

    // Drain remaining 60 old tap events.
    for (int i = 0; i < 60; ++i) {
        ASSERT_TRUE(queue.pop().has_value());
    }
    EXPECT_FALSE(queue.pop().has_value());

    // A fresh touch sequence is accepted normally.
    const InputEvent fresh_down{TouchEvent{1, 2, TouchAction::down}};
    const InputEvent fresh_move{TouchEvent{3, 4, TouchAction::move}};
    const InputEvent fresh_up{TouchEvent{5, 6, TouchAction::up}};
    queue.push(fresh_down);
    queue.push(fresh_move);
    queue.push(fresh_up);
    EXPECT_EQ(queue.pop(), std::optional<InputEvent>{fresh_down});
    EXPECT_EQ(queue.pop(), std::optional<InputEvent>{fresh_move});
    EXPECT_EQ(queue.pop(), std::optional<InputEvent>{fresh_up});
    EXPECT_EQ(queue.dropped(), 7u);
}

TEST(ScreenGate, InputQueueSeventeenthHeldKeyEvictsOldestWithKeyUp) {
    using aa::ipc::InputEvent;
    using aa::ipc::KeyEvent;

    aa::tools::ScreenInputQueue queue;
    for (int k = 0; k < 16; ++k) {
        const InputEvent press{KeyEvent{100 + k, true}};
        queue.push(press);
        ASSERT_EQ(queue.pop(), std::optional<InputEvent>{press});
    }
    const InputEvent seventeenth{KeyEvent{116, true}};
    const InputEvent evicted_up{KeyEvent{100, false}};
    queue.push(seventeenth);
    EXPECT_EQ(queue.pop(), std::optional<InputEvent>{evicted_up});
    EXPECT_EQ(queue.pop(), std::optional<InputEvent>{seventeenth});
    EXPECT_FALSE(queue.pop().has_value());
    EXPECT_EQ(queue.dropped(), 0u);
}

TEST(ScreenGate, InputQueueResetLinkAndCountDropPreserveGateAndCount) {
    using aa::ipc::InputEvent;
    using aa::ipc::KeyEvent;
    using aa::ipc::TouchAction;
    using aa::ipc::TouchEvent;

    aa::tools::ScreenInputQueue queue;
    constexpr std::uint64_t kToken = 0x123456789ABCDEF0ULL;
    (void)queue.set_gate(true, kToken);
    const auto before = queue.snapshot();

    queue.push_for_epoch(InputEvent{TouchEvent{10, 20, TouchAction::down}}, before.epoch);
    ASSERT_TRUE(queue.pop().has_value());
    queue.push_for_epoch(InputEvent{TouchEvent{30, 40, TouchAction::move}}, before.epoch);
    queue.push_for_epoch(InputEvent{KeyEvent{23, true}}, before.epoch);

    queue.reset_link();
    EXPECT_EQ(queue.snapshot(), before);
    EXPECT_FALSE(queue.pop().has_value());
    EXPECT_EQ(queue.dropped(), 2u);

    std::vector<InputEvent> releases;
    EXPECT_EQ(queue.set_gate(false, 0, &releases), 2u);
    EXPECT_TRUE(releases.empty());

    queue.count_drop();
    queue.count_drop();
    EXPECT_EQ(queue.dropped(), 4u);
}

TEST(ScreenGate, InputQueueResetLinkDropsTheRestOfAGestureTheNewLinkNeverSaw) {
    using aa::ipc::InputEvent;
    using aa::ipc::KeyEvent;
    using aa::ipc::TouchAction;
    using aa::ipc::TouchEvent;

    aa::tools::ScreenInputQueue queue;
    queue.push(TouchEvent{10, 20, TouchAction::down});
    queue.push(KeyEvent{23, true});
    ASSERT_TRUE(queue.pop().has_value());
    ASSERT_TRUE(queue.pop().has_value());
    queue.reset_link();

    queue.push(TouchEvent{11, 21, TouchAction::move});
    queue.push(TouchEvent{12, 22, TouchAction::up});
    queue.push(KeyEvent{23, false});
    EXPECT_FALSE(queue.pop().has_value());
    EXPECT_EQ(queue.dropped(), 3u);

    const InputEvent down{TouchEvent{1, 2, TouchAction::down}};
    const InputEvent key{KeyEvent{23, true}};
    queue.push(down);
    queue.push(key);
    EXPECT_EQ(queue.pop(), std::optional<InputEvent>{down});
    EXPECT_EQ(queue.pop(), std::optional<InputEvent>{key});
}

TEST(ScreenGate, HideWithReentrantSendReleasesFingerAndKeyBeforeNativeFocus) {
    using aa::ipc::InputEvent;
    using aa::ipc::KeyEvent;
    using aa::ipc::TouchAction;
    using aa::ipc::TouchEvent;

    aa::session::test::MapTrustStore trust;
    const aa::trust::PhoneIdentity phone{"reentrant-hide-release"};
    trust.set(phone, aa::trust::Decision::approved);
    aa::session::test::ManualClock clock;
    wiredtest::CaptureSink capture;
    aa::diagnostics::Diagnostics diagnostics{capture};
    wiredtest::ScriptedTransport transport;
    VideoOutlet outlet{[](const std::string&) {}};
    aa::app::WiredSessionConfig config;
    config.lifecycle.link = aa::session::LinkKind::wireless;
    config.input_enabled = true;
    config.input = aa::input::CapabilityDescriptor::bench_defaults();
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

    aa::tools::ScreenGate gate{true};
    aa::tools::ScreenInputQueue queue;
    const auto set_input = [&](bool visible) {
        std::vector<InputEvent> releases;
        (void)queue.set_visible(visible, !visible ? &releases : nullptr);
        if (!visible && !releases.empty()) {
            gate.defer_releases(std::move(releases));
        }
    };
    ASSERT_TRUE(gate.service(1, session, outlet, set_input));
    ASSERT_NO_FATAL_FAILURE(receive(99, p::encode(p::AvSinkSetup{p::AvSinkCodec::h264}).value()));
    ASSERT_NO_FATAL_FAILURE(receive(99, p::encode(p::AvSinkStart{-7, 0}).value()));
    ASSERT_TRUE(session.apply(aa::session::Event::negotiation_succeeded));
    auto pair = videotest::make_pair({});
    ASSERT_TRUE(pair.has_value());
    outlet.install(std::move(pair.value().producer));
    ASSERT_TRUE(gate.service(2, session, outlet, set_input));
    ASSERT_TRUE(gate.visible());

    // Deliver both a touch-down and a key-down to the phone.
    const InputEvent down{TouchEvent{100, 120, TouchAction::down}};
    const InputEvent key_down{KeyEvent{66, true}};
    queue.push(down);
    queue.push(key_down);
    ASSERT_TRUE(session.submit_input(*queue.pop()));
    ASSERT_TRUE(session.submit_input(*queue.pop()));
    const auto sends_before = session.input_sends();
    const auto frames_before = transport.sent_count();

    // Simulate TcpIo::wait running ScreenGate::service inside every write.
    unsigned reentries = 0;
    transport.on_send = [&]() -> aa::core::Result<void> {
        ++reentries;
        return gate.service(3, session, outlet, set_input);
    };
    ASSERT_TRUE(gate.service(3, session, outlet, set_input));
    transport.on_send = {};

    EXPECT_GT(reentries, 0u);
    EXPECT_TRUE(gate.closed_at(3));
    EXPECT_EQ(session.input_sends(), sends_before + 2u);
    EXPECT_EQ(transport.sent_count(), frames_before + 3u);
    // Final frame on the wire must be video native focus (channel 99), after input (channel 104).
    EXPECT_EQ(transport.last_sent()[0], static_cast<std::byte>(99));
}

TEST(ScreenGate, HideDuringFingerDownSendDeliversTouchUpBeforeNativeFocus) {
    using aa::ipc::InputEvent;
    using aa::ipc::TouchAction;
    using aa::ipc::TouchEvent;

    aa::session::test::MapTrustStore trust;
    const aa::trust::PhoneIdentity phone{"hide-during-down-send"};
    trust.set(phone, aa::trust::Decision::approved);
    aa::session::test::ManualClock clock;
    wiredtest::CaptureSink capture;
    aa::diagnostics::Diagnostics diagnostics{capture};
    wiredtest::ScriptedTransport transport;
    VideoOutlet outlet{[](const std::string&) {}};
    aa::app::WiredSessionConfig config;
    config.lifecycle.link = aa::session::LinkKind::wireless;
    config.input_enabled = true;
    config.input = aa::input::CapabilityDescriptor::bench_defaults();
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

    aa::tools::ScreenGate gate{true};
    aa::tools::ScreenInputQueue queue;
    const auto set_input = [&](bool visible) {
        std::vector<InputEvent> releases;
        (void)queue.set_visible(visible, !visible ? &releases : nullptr);
        if (!visible && !releases.empty()) {
            gate.defer_releases(std::move(releases));
        }
    };
    ASSERT_TRUE(gate.service(1, session, outlet, set_input));
    ASSERT_NO_FATAL_FAILURE(receive(99, p::encode(p::AvSinkSetup{p::AvSinkCodec::h264}).value()));
    ASSERT_NO_FATAL_FAILURE(receive(99, p::encode(p::AvSinkStart{-7, 0}).value()));
    ASSERT_TRUE(session.apply(aa::session::Event::negotiation_succeeded));
    auto pair = videotest::make_pair({});
    ASSERT_TRUE(pair.has_value());
    outlet.install(std::move(pair.value().producer));
    ASSERT_TRUE(gate.service(2, session, outlet, set_input));
    ASSERT_TRUE(gate.visible());

    const InputEvent down{TouchEvent{100, 120, TouchAction::down}};
    queue.push(down);
    const auto popped = queue.pop();
    ASSERT_TRUE(popped.has_value());

    // Hide arrives inside the finger-down write itself.
    bool hid_during_send = false;
    transport.on_send = [&]() -> aa::core::Result<void> {
        if (!hid_during_send) {
            hid_during_send = true;
            return gate.service(3, session, outlet, set_input);
        }
        return {};
    };
    ASSERT_TRUE(session.submit_input(*popped));
    transport.on_send = {};
    ASSERT_TRUE(hid_during_send);
    EXPECT_FALSE(gate.visible());
    EXPECT_FALSE(gate.closed_at(3));

    const auto sends_after_down = session.input_sends();
    const auto frames_after_down = transport.sent_count();
    ASSERT_TRUE(gate.service(3, session, outlet, set_input));
    EXPECT_TRUE(gate.closed_at(3));
    EXPECT_EQ(session.input_sends(), sends_after_down + 1u);
    EXPECT_EQ(transport.sent_count(), frames_after_down + 2u);
    EXPECT_EQ(transport.last_sent()[0], static_cast<std::byte>(99));
}

TEST(ScreenGate, InputQueueMultiTouchPreservesAllAcceptedReleasesInOrder) {
    using aa::ipc::InputEvent;
    using aa::ipc::KeyEvent;
    using aa::ipc::TouchAction;
    using aa::ipc::TouchEvent;

    aa::tools::ScreenInputQueue queue;
    const InputEvent down1{TouchEvent{10, 10, TouchAction::down}};
    const InputEvent down2{TouchEvent{20, 20, TouchAction::down}};
    const InputEvent key_down{KeyEvent{66, true}};
    queue.push(down1);
    // Simulate first touch-down already sent to phone before stall.
    ASSERT_EQ(queue.pop(), std::optional<InputEvent>{down1});
    queue.push(down2);
    queue.push(key_down);

    for (std::uint32_t i = 1; i <= 80; ++i) {
        queue.push(InputEvent{TouchEvent{30 + i, 40 + i, TouchAction::move}});
    }
    const InputEvent key_up{KeyEvent{66, false}};
    const InputEvent up1{TouchEvent{110, 120, TouchAction::up}};
    const InputEvent up2{TouchEvent{210, 220, TouchAction::up}};
    queue.push(key_up);
    queue.push(up1);
    queue.push(up2);

    std::vector<InputEvent> drained;
    while (auto ev = queue.pop()) {
        drained.push_back(*ev);
    }
    ASSERT_EQ(drained.size(), 64u);
    EXPECT_EQ(drained[0], down2);
    EXPECT_EQ(drained[1], key_down);
    EXPECT_EQ(drained[drained.size() - 3], key_up);
    EXPECT_EQ(drained[drained.size() - 2], up1);
    EXPECT_EQ(drained[drained.size() - 1], up2);

    // 85 events pushed after down1 popped, 64 drained => 21 drops counted.
    EXPECT_EQ(queue.set_gate(false, 0), 21u);
}

TEST(ScreenGate, InputQueueScreenSwitchAwayWhileFullCountsAllDropsAndResetsState) {
    using aa::ipc::InputEvent;
    using aa::ipc::TouchAction;
    using aa::ipc::TouchEvent;

    aa::tools::ScreenInputQueue queue;
    constexpr std::uint64_t kToken1 = 0x1111222233334444ULL;
    constexpr std::uint64_t kToken2 = 0x5555666677778888ULL;
    ASSERT_EQ(queue.set_gate(true, kToken1), 0u);
    const auto epoch1 = queue.snapshot().epoch;

    queue.push_for_epoch(InputEvent{TouchEvent{5, 5, TouchAction::down}}, epoch1);
    for (std::uint32_t i = 1; i <= 80; ++i) {
        queue.push_for_epoch(InputEvent{TouchEvent{5 + i, 5 + i, TouchAction::move}}, epoch1);
    }

    // Screen switches away while queue holds 64 events and 17 moves already overflowed.
    const auto dropped_on_hide = queue.set_gate(false, 0);
    EXPECT_EQ(dropped_on_hide, 81u);
    EXPECT_FALSE(queue.pop().has_value());

    // Late release from the old epoch after switch-away is rejected and counted.
    queue.push_for_epoch(InputEvent{TouchEvent{85, 85, TouchAction::up}}, epoch1);
    const auto dropped_on_show = queue.set_gate(true, kToken2);
    EXPECT_EQ(dropped_on_show, 82u);

    // Fresh open period starts clean with full capacity and no stale press state.
    const auto epoch2 = queue.snapshot().epoch;
    const InputEvent fresh_down{TouchEvent{1, 2, TouchAction::down}};
    const InputEvent fresh_up{TouchEvent{3, 4, TouchAction::up}};
    queue.push_for_epoch(fresh_down, epoch2);
    queue.push_for_epoch(fresh_up, epoch2);
    EXPECT_EQ(queue.pop(), std::optional<InputEvent>{fresh_down});
    EXPECT_EQ(queue.pop(), std::optional<InputEvent>{fresh_up});
    EXPECT_FALSE(queue.pop().has_value());
}
} // namespace
