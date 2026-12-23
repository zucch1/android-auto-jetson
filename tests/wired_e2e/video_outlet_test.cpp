// SPDX-License-Identifier: GPL-3.0-or-later
#include "../../tools/wired-receiver/VideoOutlet.hpp"
#include "../../tools/aa-test-receiver/annexb_units.hpp"
#include "harness.hpp"
#include "../session/Fakes.hpp"
#include "../video_socket/large_au_fixture.hpp"
#include "../video_socket/pair.hpp"

#include <gtest/gtest.h>
#include <aa/consumer/Decode.hpp>
#include <aa/ipc/VideoSocket.hpp>
#include <algorithm>
#include <array>
#include <atomic>
#include <map>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fstream>
#include <iterator>
#include <regex>
#include <fcntl.h>
#include <new>
#include <sys/socket.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>

namespace {
namespace p = aa::protocol;
namespace tr = aa::transport;
using aa::core::Milliseconds;
using aa::wired_receiver::VideoOutlet;

TEST(WiredReceiver, WirelessStartupIdrIsRequestedAtVideoStartBeforeActive) {
    using namespace std::chrono_literals;
    aa::session::test::MapTrustStore trust;
    const aa::trust::PhoneIdentity phone{"synthetic-wireless-video-peer"};
    trust.set(phone, aa::trust::Decision::approved);
    aa::session::test::ManualClock clock;
    wiredtest::CaptureSink capture;
    aa::diagnostics::Diagnostics diagnostics{capture};
    wiredtest::ScriptedTransport transport;
    std::vector<std::string> logs;
    VideoOutlet outlet{[&](const std::string& line) { logs.push_back(line); }};
    aa::app::WiredSessionConfig config;
    config.lifecycle.link = aa::session::LinkKind::wireless;
    config.on_video_start = [&] { return outlet.request_startup_idr(); };
    aa::app::WiredSession session{{trust, clock, diagnostics}, config};
    auto now = std::chrono::steady_clock::time_point{10s};
    outlet.set_idr_recovery({
        [&] { return session.video_projecting(); },
        [&] { return session.request_video_idr(); },
        [&] { return now; },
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
    const auto receive = [&](std::vector<std::byte> payload) {
        auto frames = tr::encode_message({99, tr::MessageKind::specific, std::move(payload)},
                                         tr::Encryption::encrypted, cipher);
        ASSERT_TRUE(frames);
        for (auto& frame : frames.value()) { transport.push_inbound(std::move(frame)); }
        ASSERT_TRUE(session.poll_transport());
    };

    ASSERT_NO_FATAL_FAILURE(receive(p::encode(p::AvSinkSetup{p::AvSinkCodec::h264}).value()));
    ASSERT_FALSE(session.video_projecting());
    EXPECT_EQ(outlet.idr_snapshot().total_requests, 0u);
    const auto before = transport.sent_count();
    ASSERT_NO_FATAL_FAILURE(receive({std::byte{0}, std::byte{1}})); // staged codec config
    EXPECT_EQ(transport.sent_count(), before);

    // No VideoProducer, consumer IPC, or media data has arrived yet.
    const auto start = p::encode(p::AvSinkStart{7, 0}).value();
    ASSERT_NO_FATAL_FAILURE(receive(start));
    ASSERT_EQ(session.state(), aa::session::State::negotiating);
    ASSERT_EQ(transport.sent_count(), before + 2);
    const auto config_ack = tr::decode_frame(transport.sent_frames()[before]);
    ASSERT_TRUE(config_ack);
    const auto ack_payload = cipher->open(config_ack.value().payload);
    ASSERT_TRUE(ack_payload);
    EXPECT_EQ(ack_payload.value(), p::encode_av_sink_ack(7).value());
    const auto frame = tr::decode_frame(transport.last_sent());
    ASSERT_TRUE(frame);
    EXPECT_EQ(frame.value().header.channel, 99);
    const auto nudge = cipher->open(frame.value().payload);
    ASSERT_TRUE(nudge);
    EXPECT_EQ(nudge.value(), p::encode(p::VideoFocusNotification{p::VideoFocusMode::projected, true}).value());
    ASSERT_EQ(outlet.idr_snapshot().last_request_at, now);
    EXPECT_NE(std::find(logs.begin(), logs.end(), aa::ipc::idr_requested_json("producer", "video_start")),
              logs.end());

    ASSERT_NO_FATAL_FAILURE(receive(start));
    EXPECT_EQ(transport.sent_count(), before + 2) << "duplicate start";
    ASSERT_TRUE(session.apply(aa::session::Event::negotiation_succeeded));
    EXPECT_TRUE(std::any_of(capture.jsons.begin(), capture.jsons.end(), [](const std::string& event) {
        return event.find("\"to_state\":\"active\"") != std::string::npos &&
               event.find("\"transport\":\"wireless\"") != std::string::npos;
    }));
    auto pair = videotest::make_pair({});
    ASSERT_TRUE(pair);
    outlet.install(std::move(pair.value().producer));
    now += aa::ipc::kIdrRequestMinInterval - 1ms;
    ASSERT_TRUE(outlet.service_pending());
    EXPECT_EQ(transport.sent_count(), before + 2);
    now += 1ms;
    ASSERT_TRUE(outlet.service_pending());
    EXPECT_EQ(transport.sent_count(), before + 3) << "retry needs no incoming frames";
    auto data = std::vector<std::byte>(10, std::byte{0});
    data.insert(data.end(), wiredtest::kVideoIdr.begin(), wiredtest::kVideoIdr.end());
    ASSERT_NO_FATAL_FAILURE(receive(data));
    now += aa::ipc::kIdrRequestMinInterval;
    ASSERT_TRUE(outlet.service_pending());
    EXPECT_EQ(transport.sent_count(), before + 4) << "stop retrying after the keyframe's ACK";
}

TEST(WiredReceiver, ConsumerDisconnectKeepsMediaAckAndReplacementDelivery) {
    // Given an authenticated session delivering through the actual outlet/socket.
    aa::session::test::MapTrustStore trust;
    const aa::trust::PhoneIdentity phone{"synthetic-video-peer-test"};
    trust.set(phone, aa::trust::Decision::approved);
    aa::session::test::ManualClock clock;
    wiredtest::CaptureSink capture;
    aa::diagnostics::Diagnostics diagnostics{capture};
    wiredtest::ScriptedTransport transport;
    std::vector<std::string> logs;
    VideoOutlet outlet{[&](const std::string& line) { logs.push_back(line); }};
    auto pair = videotest::make_pair({});
    ASSERT_TRUE(pair);
    const int producer_fd = pair.value().producer.native_handle();
    outlet.install(std::move(pair.value().producer));
    aa::app::WiredSession session{{trust, clock, diagnostics}};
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
    const auto receive = [&](std::vector<std::byte> payload) -> aa::core::Result<bool> {
        auto frames = tr::encode_message({99, tr::MessageKind::specific, std::move(payload)},
                                         tr::Encryption::encrypted, cipher);
        if (!frames) { return frames.error(); }
        for (auto& frame : frames.value()) { transport.push_inbound(std::move(frame)); }
        return session.poll_transport();
    };
    ASSERT_TRUE(receive(p::encode(p::AvSinkSetup{p::AvSinkCodec::h264}).value()));
    ASSERT_TRUE(receive(p::encode(p::AvSinkStart{-7, 0}).value()));
    auto data = std::vector<std::byte>(10, std::byte{0});
    data.insert(data.end(), wiredtest::kVideoIdr.begin(), wiredtest::kVideoIdr.end());
    ASSERT_TRUE(receive(data));
    ASSERT_TRUE(pair.value().consumer.receive(Milliseconds{500}));
    EXPECT_EQ(pair.value().consumer.access_unit().frame, 1U);
    ASSERT_TRUE(session.apply(aa::session::Event::negotiation_succeeded));
    ASSERT_EQ(session.state(), aa::session::State::active);
    const auto channel_opens = session.channel_opens();
    const auto auth_completes = session.auth_completes();

    // When the local consumer dies, not the phone link.
    pair.value().consumer.close();
    const auto before = transport.sent_count();
    const auto disconnected = receive(data);

    // Then the failed unit is ACKed, the dead producer is retired, and no relink occurs.
    ASSERT_TRUE(disconnected) << aa::to_string(disconnected.error().code());
    EXPECT_EQ(transport.sent_count(), before + 1);
    const auto frame = tr::decode_frame(transport.last_sent());
    ASSERT_TRUE(frame);
    EXPECT_EQ(frame.value().header.encryption, tr::Encryption::encrypted);
    const auto ack = cipher->open(frame.value().payload);
    ASSERT_TRUE(ack);
    EXPECT_EQ(ack.value(), p::encode_av_sink_ack(-7).value());
    errno = 0;
    EXPECT_EQ(::fcntl(producer_fd, F_GETFD), -1);
    EXPECT_EQ(errno, EBADF);
    ASSERT_TRUE(receive(data)); // No consumer: still ACK, no attempt on dead producer.
    EXPECT_EQ(transport.sent_count(), before + 2);

    auto replacement = videotest::make_pair({});
    ASSERT_TRUE(replacement);
    outlet.install(std::move(replacement.value().producer));
    auto non_idr = data;
    non_idr[14] = std::byte{0x41};
    ASSERT_TRUE(receive(non_idr));
    const auto waiting = replacement.value().consumer.receive(Milliseconds{0});
    ASSERT_FALSE(waiting);
    EXPECT_EQ(waiting.error().code(), aa::ErrorCode::timeout);
    for (std::uint64_t delivered = 2; delivered <= 31; ++delivered) {
        clock.set(aa::core::Nanoseconds{static_cast<std::int64_t>(delivered * 100)});
        ASSERT_TRUE(receive(delivered == 2 ? data : non_idr));
        ASSERT_TRUE(replacement.value().consumer.receive(Milliseconds{500}));
        const auto& unit = replacement.value().consumer.access_unit();
        EXPECT_EQ(unit.frame, delivered + 3); // Failed send + no-consumer + waiting-IDR consumed frame IDs.
        EXPECT_EQ(unit.timestamp_ns, delivered * 100);
        EXPECT_EQ(unit.idr, delivered == 2);
    }
    EXPECT_EQ(transport.sent_count(), before + 33);
    EXPECT_TRUE(session.authenticated());
    EXPECT_EQ(session.state(), aa::session::State::active);
    EXPECT_TRUE(cipher->is_active());
    EXPECT_EQ(session.auth_completes(), auth_completes);
    EXPECT_EQ(session.channel_opens(), channel_opens);
    EXPECT_EQ(transport.close_calls(), 0);
    EXPECT_FALSE(session.failure());
    EXPECT_FALSE(capture.contains("reconnecting"));
    EXPECT_NE(std::find(logs.begin(), logs.end(), "{\"event\":\"video_sent\",\"units\":31}"), logs.end());
    outlet.close(); // Flush cumulative drops, including disconnect, absence and waiting IDR.
    EXPECT_EQ(logs.back(), "{\"event\":\"decode_stats\",\"frame_drops\":3}");
}

TEST(WiredReceiver, VideoOutletRoutesPeriodicRecordsToMediaLogOnly) {
    // Given an outlet with a separate media (rate-limited) log, and no consumer.
    std::vector<std::string> lifecycle;
    std::vector<std::pair<std::string, std::string>> media;
    VideoOutlet outlet{[&](const std::string& line) { lifecycle.push_back(line); },
                       [&](std::string_view kind, const std::string& line) {
                           media.emplace_back(std::string{kind}, line);
                       }};
    // When the phone's video is dropped (audit L13: phone-driven periodic records).
    ASSERT_TRUE(outlet.on_message({{p::ChannelRole::video, 1, {}}, wiredtest::kVideoIdr}));
    // Then they reach the media log by kind and the lifecycle log stays silent.
    EXPECT_TRUE(lifecycle.empty());
    ASSERT_EQ(media.size(), 3U);
    EXPECT_EQ(media[0].first, "video_ingress");
    EXPECT_EQ(media[1].first, "video_dropped");
    EXPECT_EQ(media[2].first, "decode_stats");
}

TEST(WiredReceiver, VideoOutletFinalDecodeStatsReachLifecycleSinkAfterAPeriodicCopy) {
    // Given the periodic decode_stats for the current count already went to the
    // lossy media sink (which a stalled stdout may have dropped).
    std::vector<std::string> lifecycle;
    std::vector<std::pair<std::string, std::string>> media;
    VideoOutlet outlet{[&](const std::string& line) { lifecycle.push_back(line); },
                       [&](std::string_view kind, const std::string& line) {
                           media.emplace_back(std::string{kind}, line);
                       }};
    ASSERT_TRUE(outlet.on_message({{p::ChannelRole::video, 1, {}}, wiredtest::kVideoIdr}));
    ASSERT_EQ(media.size(), 3U);
    ASSERT_EQ(media[0].first, "video_ingress");
    ASSERT_EQ(media[2].second, "{\"event\":\"decode_stats\",\"frame_drops\":1}");
    // When the outlet closes (twice: explicit close, then the destructor's).
    outlet.close();
    outlet.close();
    // Then the final cumulative counts reach the lifecycle sink exactly once.
    ASSERT_EQ(lifecycle.size(), 2U);
    EXPECT_EQ(lifecycle[0], "{\"event\":\"video_ingress_summary\",\"frames\":1}");
    EXPECT_EQ(lifecycle[1], "{\"event\":\"decode_stats\",\"frame_drops\":1}");
}

TEST(WiredReceiver, VideoOutletUnrelatedSocketIoStillPropagates) {
    // Given a connected peer but a locally disabled producer write side.
    auto pair = videotest::make_pair({});
    ASSERT_TRUE(pair);
    ASSERT_EQ(::shutdown(pair.value().producer.native_handle(), SHUT_WR), 0);
    VideoOutlet outlet{[](const std::string&) {}};
    outlet.install(std::move(pair.value().producer));
    // When a real socket send fails without a peer hangup.
    const auto result = outlet.on_message({{p::ChannelRole::video, 1, {}}, wiredtest::kVideoIdr});
    // Then it is not treated as consumer loss.
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code(), aa::ErrorCode::transport_io);
}

TEST(WiredReceiver, MalformedVideoStillPropagatesWithoutAck) {
    // Given the actual AV boundary, with an outlet but malformed media framing.
    VideoOutlet outlet{[](const std::string&) {}};
    std::size_t replies{};
    aa::channels::AvSink sink{wiredtest::golden_services().front(), outlet,
        [&](const std::vector<std::byte>&) -> aa::core::Result<void> { ++replies; return {}; }};
    const auto setup = p::encode(p::AvSinkSetup{p::AvSinkCodec::h264}).value();
    const auto start = p::encode(p::AvSinkStart{1, 0}).value();
    ASSERT_TRUE(sink.on_message({{p::ChannelRole::video, 1, {}}, setup}));
    ASSERT_TRUE(sink.on_message({{p::ChannelRole::video, 2, {}}, start}));
    const auto before = replies;
    const std::vector<std::byte> malformed{std::byte{0}, std::byte{0}};
    // When the data header is truncated.
    const auto result = sink.on_message({{p::ChannelRole::video, 3, {}}, malformed});
    // Then protocol errors still reach the caller, without granting media credit.
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code(), aa::ErrorCode::protocol_malformed_message);
    EXPECT_EQ(replies, before);
}

int connect_raw_video_client(const std::string &path) {
    const int fd = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return -1;
    }
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
    if (::connect(fd, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

void retire_video_runtime_dir(const std::string &runtime_dir) {
    const auto path = aa::ipc::video_socket_path_in(runtime_dir);
    videotest::remove_startup_lock(path.value);
    (void)::rmdir((runtime_dir + "/android-auto-receiver").c_str());
    (void)::rmdir(runtime_dir.c_str());
}

TEST(WiredReceiver, AcceptConsumerAdmitsLimitsRecordDelayedWithinBound) {
    const std::string runtime_dir = videotest::private_runtime_dir();
    ASSERT_FALSE(runtime_dir.empty());
    const auto path = aa::ipc::video_socket_path_in(runtime_dir);
    auto server = aa::ipc::VideoServer::listen(path, {{}, aa::ipc::current_uid()});
    ASSERT_TRUE(server.has_value()) << aa::to_string(server.error().code());
    const int fd = connect_raw_video_client(path.value);
    ASSERT_GE(fd, 0);
    aa::core::Result<aa::ipc::VideoProducer> accepted{aa::Error{aa::ErrorCode::internal}};
    std::thread acceptor([&] { accepted = server.value().accept_consumer(Milliseconds{1500}); });
    std::this_thread::sleep_for(std::chrono::milliseconds{150});
    std::array<std::uint8_t, aa::ipc::kLimitsRecordBytes> record{};
    aa::ipc::encode_limits_record(record, {});
    ASSERT_EQ(::send(fd, record.data(), record.size(), MSG_NOSIGNAL),
              static_cast<ssize_t>(record.size()));
    std::array<std::uint8_t, aa::ipc::kLimitsRecordBytes> peer{};
    (void)::recv(fd, peer.data(), peer.size(), 0);
    acceptor.join();
    ASSERT_TRUE(accepted.has_value())
        << "delayed limits record inside the positive bound was not admitted: "
        << aa::to_string(accepted.error().code());
    accepted.value().close();
    ::close(fd);
    server.value().close();
    retire_video_runtime_dir(runtime_dir);
}

TEST(WiredReceiver, AcceptConsumerTimesOutWhenLimitsRecordAbsent) {
    const std::string runtime_dir = videotest::private_runtime_dir();
    ASSERT_FALSE(runtime_dir.empty());
    const auto path = aa::ipc::video_socket_path_in(runtime_dir);
    auto server = aa::ipc::VideoServer::listen(path, {{}, aa::ipc::current_uid()});
    ASSERT_TRUE(server.has_value()) << aa::to_string(server.error().code());
    const int fd = connect_raw_video_client(path.value);
    ASSERT_GE(fd, 0);
    aa::core::Result<aa::ipc::VideoProducer> accepted{aa::Error{aa::ErrorCode::internal}};
    std::thread acceptor([&] { accepted = server.value().accept_consumer(Milliseconds{300}); });
    acceptor.join();
    ::close(fd);
    ASSERT_FALSE(accepted.has_value()) << "absent limits record still produced a producer";
    EXPECT_EQ(accepted.error().code(), aa::ErrorCode::timeout);
    server.value().close();
    retire_video_runtime_dir(runtime_dir);
}
} // namespace

TEST(WiredReceiver, CodecSpecificRandomAccessDetection) {
    using aa::wired_receiver::is_idr_au;
    EXPECT_TRUE(is_idr_au({0,0,1,0x65,1},p::VideoCodec::h264));
    EXPECT_TRUE(is_idr_au({0,0,1,0x26,1},p::VideoCodec::h265));
    EXPECT_TRUE(is_idr_au({0x82,0x49,0x83,0x42},p::VideoCodec::vp9));
    EXPECT_FALSE(is_idr_au({0x86,0x49,0x83,0x42},p::VideoCodec::vp9));
    EXPECT_FALSE(is_idr_au({0x82,0x49},p::VideoCodec::vp9));
    bool reduced = false;
    EXPECT_TRUE(is_idr_au({0x0a,1,0,0x32,1,0},p::VideoCodec::av1,&reduced));
    EXPECT_FALSE(is_idr_au({0x32,1,0x20},p::VideoCodec::av1,&reduced));
    EXPECT_FALSE(is_idr_au({0x32,1,0x80},p::VideoCodec::av1,&reduced));
    EXPECT_FALSE(is_idr_au({0x32,127,0},p::VideoCodec::av1,&reduced));
    EXPECT_TRUE(is_idr_au({0x0a,1,8,0x32,1,0x80},p::VideoCodec::av1,&reduced));
}

#include <aa/diagnostics/SafeLogSink.hpp>

TEST(WiredReceiver, VideoOutletLogsAtNegotiatedSixtyFpsCadence) {
    // Given: an outlet without a consumer receiving 60 fps metadata.
    std::vector<std::string> drop_logs;
    VideoOutlet drop_outlet{[&](const std::string& line) { drop_logs.push_back(line); }};
    p::MessageHeader header60{p::ChannelRole::video, 1, {100}};
    header60.video_profile = p::VideoProfile{1920, 1080, 60};
    for (int i = 0; i < 62; ++i) {
        ASSERT_TRUE(drop_outlet.on_message({header60, wiredtest::kVideoIdr}));
    }
    EXPECT_NE(std::find(drop_logs.begin(), drop_logs.end(),
                        "{\"event\":\"video_dropped\",\"reason\":\"no_consumer\",\"count\":1}"),
              drop_logs.end());
    EXPECT_EQ(std::find(drop_logs.begin(), drop_logs.end(),
                        "{\"event\":\"video_dropped\",\"reason\":\"no_consumer\",\"count\":31}"),
              drop_logs.end());
    EXPECT_NE(std::find(drop_logs.begin(), drop_logs.end(),
                        "{\"event\":\"video_dropped\",\"reason\":\"no_consumer\",\"count\":61}"),
              drop_logs.end());

    // And: an outlet with a consumer sending 60 fps frames emits video_sent every 60 frames.
    auto pair = videotest::make_pair({});
    ASSERT_TRUE(pair);
    std::vector<std::string> sent_logs;
    VideoOutlet send_outlet{[&](const std::string& line) { sent_logs.push_back(line); }};
    send_outlet.install(std::move(pair.value().producer));
    for (int i = 1; i <= 62; ++i) {
        header60.sequence = static_cast<std::uint64_t>(i);
        header60.timestamp = aa::core::Nanoseconds{i * 100};
        ASSERT_TRUE(send_outlet.on_message({header60, wiredtest::kVideoIdr}));
        ASSERT_TRUE(pair.value().consumer.receive(Milliseconds{500}));
    }
    EXPECT_NE(std::find(sent_logs.begin(), sent_logs.end(), "{\"event\":\"video_sent\",\"units\":1}"),
              sent_logs.end());
    EXPECT_EQ(std::find(sent_logs.begin(), sent_logs.end(), "{\"event\":\"video_sent\",\"units\":31}"),
              sent_logs.end());
    EXPECT_NE(std::find(sent_logs.begin(), sent_logs.end(), "{\"event\":\"video_sent\",\"units\":61}"),
              sent_logs.end());
}

TEST(WiredReceiver, SessionNegotiatingEachCodecLogsWithoutRedactionOrRejection) {
    struct LogCapture final : aa::core::LogSink {
        std::string message;
        std::vector<aa::core::LogField> fields;
        void write(const aa::core::LogEvent& event) override {
            message = event.message;
            fields = event.fields;
        }
    };
    for (const auto codec : p::kVideoCodecs) {
        SCOPED_TRACE(p::codec_name(codec));
        aa::session::test::MapTrustStore trust;
        const aa::trust::PhoneIdentity phone{"codec-log-test-phone"};
        trust.set(phone, aa::trust::Decision::approved);
        aa::session::test::ManualClock clock;
        wiredtest::CaptureSink capture;
        aa::diagnostics::Diagnostics diagnostics{capture};
        LogCapture log_capture;
        aa::diagnostics::SafeLogSink safe_log{log_capture};
        wiredtest::ScriptedTransport transport;
        std::vector<std::string> outlet_logs;
        VideoOutlet outlet{[&](const std::string& line) { outlet_logs.push_back(line); }};
        auto pair = videotest::make_pair({});
        ASSERT_TRUE(pair);
        outlet.install(std::move(pair.value().producer));

        auto services = wiredtest::golden_services();
        std::get<p::VideoConfiguration>(services.front().configuration).profiles = {
            {1280, 720, 30, codec}};
        aa::app::WiredSession session{{trust, clock, diagnostics}};
        ASSERT_TRUE(session.configure(services));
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

        const auto receive = [&](std::vector<std::byte> payload) -> aa::core::Result<bool> {
            auto frames = tr::encode_message({99, tr::MessageKind::specific, std::move(payload)},
                                             tr::Encryption::encrypted, cipher);
            if (!frames) { return frames.error(); }
            for (auto& frame : frames.value()) { transport.push_inbound(std::move(frame)); }
            return session.poll_transport();
        };
        ASSERT_TRUE(receive(p::encode(p::AvSinkSetup{static_cast<p::AvSinkCodec>(codec)}).value()));
        ASSERT_TRUE(receive(p::encode(p::AvSinkStart{1, 0}).value()));
        const std::vector<std::byte> idr = [&] {
            std::vector<std::byte> bytes(10, std::byte{0});
            switch (codec) {
            case p::VideoCodec::h264:
                bytes.insert(bytes.end(), wiredtest::kVideoIdr.begin(), wiredtest::kVideoIdr.end());
                break;
            case p::VideoCodec::h265:
                bytes.insert(bytes.end(), {std::byte{0}, std::byte{0}, std::byte{1}, std::byte{0x26}, std::byte{1}});
                break;
            case p::VideoCodec::vp9:
                bytes.insert(bytes.end(), {std::byte{0x82}, std::byte{0x49}, std::byte{0x83}, std::byte{0x42}});
                break;
            case p::VideoCodec::av1:
                bytes.insert(bytes.end(), {std::byte{0x0a}, std::byte{1}, std::byte{0}, std::byte{0x32}, std::byte{1}, std::byte{0}});
                break;
            }
            return bytes;
        }();
        ASSERT_TRUE(receive(idr));
        ASSERT_TRUE(pair.value().consumer.receive(Milliseconds{500}));
        const auto negotiated = pair.value().consumer.access_unit().profile;
        ASSERT_TRUE(negotiated);
        EXPECT_EQ(negotiated->codec, codec);
        const std::string codec_str{p::codec_name(negotiated->codec)};

        aa::diagnostics::Event event{};
        event.kind = aa::diagnostics::EventKind::capability_negotiated;
        event.fields.push_back(aa::diagnostics::EventField::text("codec", codec_str));
        diagnostics.emit(event);
        EXPECT_TRUE(capture.contains(std::string{"\"codec\":\""} + codec_str + "\""));
        EXPECT_FALSE(capture.contains("[redacted]"));

        safe_log.write({aa::core::LogLevel::info, "capability_negotiated", {{"codec", codec_str}}});
        EXPECT_EQ(log_capture.message, "capability_negotiated");
        ASSERT_EQ(log_capture.fields.size(), 1u);
        EXPECT_EQ(log_capture.fields[0].value, codec_str);
        EXPECT_NE(std::find_if(outlet_logs.begin(), outlet_logs.end(), [&](const std::string& line) {
            return line.starts_with("{\"event\":\"video_profile\",\"width\":1280,\"height\":720,\"fps\":30,\"codec\":\""
                                    + codec_str + "\",");
        }), outlet_logs.end());
    }
}

TEST(WiredReceiver, VideoOutletRequestsIdrOnBackpressureRespectsRateLimitAndTracksRecovery) {
    aa::session::test::MapTrustStore trust;
    const aa::trust::PhoneIdentity phone{"idr-recovery-phone"};
    trust.set(phone, aa::trust::Decision::approved);
    aa::session::test::ManualClock clock;
    wiredtest::CaptureSink capture;
    aa::diagnostics::Diagnostics diagnostics{capture};
    wiredtest::ScriptedTransport transport;
    auto steady_now = std::chrono::steady_clock::time_point{std::chrono::seconds{10}};

    std::vector<std::string> logs;
    VideoOutlet outlet{[&](const std::string& line) { logs.push_back(line); }};
    auto pair = videotest::make_pair({});
    ASSERT_TRUE(pair);
    const int producer_fd = pair.value().producer.native_handle();
    const int consumer_fd = pair.value().consumer.native_handle();
    outlet.install(std::move(pair.value().producer));

    aa::app::WiredSession session{{trust, clock, diagnostics}};
    ASSERT_TRUE(session.configure(wiredtest::golden_services()));
    ASSERT_TRUE(session.register_av_sink(p::ChannelRole::video, outlet));
    outlet.set_idr_recovery({
        [&session] { return session.video_projecting(); },
        [&session] { return session.request_video_idr(); },
        [&steady_now] { return steady_now; },
    });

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

    const auto receive = [&](std::vector<std::byte> payload) -> aa::core::Result<bool> {
        auto frames = tr::encode_message({99, tr::MessageKind::specific, std::move(payload)},
                                         tr::Encryption::encrypted, cipher);
        if (!frames) { return frames.error(); }
        aa::core::Result<bool> polled{false};
        for (auto& frame : frames.value()) {
            transport.push_inbound(std::move(frame));
            polled = session.poll_transport();
            if (!polled) { return polled.error(); }
        }
        return polled;
    };
    ASSERT_TRUE(receive(p::encode(p::AvSinkSetup{p::AvSinkCodec::h264}).value()));
    ASSERT_TRUE(receive(p::encode(p::AvSinkStart{1, 0}).value()));
    ASSERT_TRUE(session.apply(aa::session::Event::negotiation_succeeded));
    ASSERT_TRUE(session.video_projecting());

    // Initial IDR establishes profile and triggers socket buffer sizing.
    auto idr_payload = std::vector<std::byte>(10, std::byte{0});
    idr_payload.insert(idr_payload.end(), wiredtest::kVideoIdr.begin(), wiredtest::kVideoIdr.end());
    ASSERT_TRUE(receive(idr_payload));
    ASSERT_TRUE(pair.value().consumer.receive(Milliseconds{500}));
    EXPECT_NE(std::find_if(logs.begin(), logs.end(), [](const std::string& line) {
        return line.find("\"event\":\"video_socket_buffer\"") != std::string::npos &&
               line.find("\"side\":\"producer\"") != std::string::npos;
    }), logs.end());

    // Shrink socket buffers so non-IDR frames deterministically trigger EAGAIN (not EMSGSIZE).
    const int tiny_buf = 32768;
    ASSERT_EQ(::setsockopt(producer_fd, SOL_SOCKET, SO_SNDBUF, &tiny_buf, sizeof(tiny_buf)), 0);
    ASSERT_EQ(::setsockopt(consumer_fd, SOL_SOCKET, SO_RCVBUF, &tiny_buf, sizeof(tiny_buf)), 0);

    auto big_non_idr = std::vector<std::byte>(10, std::byte{0});
    big_non_idr.push_back(std::byte{0x00});
    big_non_idr.push_back(std::byte{0x00});
    big_non_idr.push_back(std::byte{0x01});
    big_non_idr.push_back(std::byte{0x41});
    big_non_idr.resize(16384, std::byte{0x55});

    auto count_logs = [&](const std::string& needle) {
        return static_cast<std::size_t>(std::count_if(logs.begin(), logs.end(), [&](const std::string& s) {
            return s.find(needle) != std::string::npos;
        }));
    };

    const auto sent_before_bp = transport.sent_count();
    for (int i = 0; i < 128 && count_logs("\"event\":\"idr_requested\"") == 0; ++i) {
        const auto res = receive(big_non_idr);
        ASSERT_TRUE(res) << aa::to_string(res.error().code()) << ": " << res.error().message();
    }
    ASSERT_EQ(count_logs("\"event\":\"idr_requested\""), 1u);
    EXPECT_NE(std::find(logs.begin(), logs.end(),
                        "{\"event\":\"idr_requested\",\"source\":\"producer\",\"reason\":\"backpressure\"}"),
              logs.end());

    // Confirm the wire frame sent to the phone is VideoFocusNotification(projected).
    const auto expected_focus =
        p::encode(p::VideoFocusNotification{p::VideoFocusMode::projected, true}).value();
    bool saw_focus_notification = false;
    for (std::size_t i = sent_before_bp; i < transport.sent_count(); ++i) {
        const auto frame = tr::decode_frame(transport.sent_frames()[i]);
        ASSERT_TRUE(frame);
        if (frame.value().header.channel == 99 &&
            frame.value().header.encryption == tr::Encryption::encrypted) {
            const auto opened = cipher->open(frame.value().payload);
            ASSERT_TRUE(opened);
            if (opened.value() == expected_focus) {
                saw_focus_notification = true;
            }
        }
    }
    EXPECT_TRUE(saw_focus_notification);

    // Inside the 250 ms cooldown window: waiting_idr drops do NOT resend.
    steady_now += std::chrono::milliseconds{100};
    ASSERT_TRUE(receive(big_non_idr));
    EXPECT_EQ(count_logs("\"event\":\"idr_requested\""), 1u);

    // At +250 ms: waiting_idr drop triggers a second IDR request.
    steady_now += std::chrono::milliseconds{150};
    ASSERT_TRUE(receive(big_non_idr));
    EXPECT_EQ(count_logs("\"event\":\"idr_requested\""), 2u);
    EXPECT_NE(std::find(logs.begin(), logs.end(),
                        "{\"event\":\"idr_requested\",\"source\":\"producer\",\"reason\":\"waiting_idr\"}"),
              logs.end());

    // Drain consumer so the recovery IDR succeeds and clears waiting_idr.
    for (;;) {
        if (!pair.value().consumer.receive(Milliseconds{0})) {
            break;
        }
    }
    steady_now += std::chrono::milliseconds{150}; // Total 400 ms since begin_wait.
    ASSERT_TRUE(receive(idr_payload));
    ASSERT_TRUE(pair.value().consumer.receive(Milliseconds{500}));
    EXPECT_EQ(count_logs("\"event\":\"idr_recovered\""), 1u);
    EXPECT_NE(std::find(logs.begin(), logs.end(),
                        "{\"event\":\"idr_recovered\",\"source\":\"producer\",\"latency_ms\":400,\"episode_requests\":2,\"total_requests\":2}"),
              logs.end());
}

TEST(WiredReceiver, VideoOutletRequestsIdrWhenLateFirstConsumerMissesInitialIdr) {
    auto steady_now = std::chrono::steady_clock::time_point{std::chrono::seconds{50}};
    std::vector<std::string> logs;
    std::vector<bool> request_modes;
    VideoOutlet outlet{[&](const std::string& line) { logs.push_back(line); }};
    outlet.set_idr_recovery({
        [] { return true; },
        {},
        [&steady_now] { return steady_now; },
        [&request_modes](bool focus_transition) -> aa::core::Result<void> {
            request_modes.push_back(focus_transition);
            return {};
        },
        aa::ipc::IdrRecoveryStrategy::auto_escalate,
    });

    // Phone starts and emits initial IDR while no consumer is installed yet.
    std::vector<std::byte> idr_bytes(10, std::byte{0});
    idr_bytes.insert(idr_bytes.end(), wiredtest::kVideoIdr.begin(), wiredtest::kVideoIdr.end());
    ASSERT_TRUE(outlet.on_message({{p::ChannelRole::video, 1, {100}}, idr_bytes}));

    // First consumer installs later; units_ == 0 and had_backpressure_ == false.
    auto pair = videotest::make_pair({});
    ASSERT_TRUE(pair);
    outlet.install(std::move(pair.value().producer));

    // Phone continues with P-frames only; consumer would stay black unless IDR recovery fires.
    std::vector<std::byte> p_frame(16, std::byte{0x41});
    p_frame[0] = std::byte{0x00};
    p_frame[1] = std::byte{0x00};
    p_frame[2] = std::byte{0x01};
    p_frame[3] = std::byte{0x41};
    ASSERT_TRUE(outlet.on_message({{p::ChannelRole::video, 2, {200}}, p_frame}));

    ASSERT_EQ(request_modes.size(), 1u);
    EXPECT_FALSE(request_modes.front()); // First step is cheap nudge.
    EXPECT_NE(std::find(logs.begin(), logs.end(),
                        "{\"event\":\"idr_requested\",\"source\":\"producer\",\"reason\":\"waiting_idr\"}"),
              logs.end());

    // Subsequent recovery IDR arrives and finishes episode 1.
    steady_now += std::chrono::milliseconds{120};
    ASSERT_TRUE(outlet.on_message({{p::ChannelRole::video, 3, {300}}, idr_bytes}));
    ASSERT_TRUE(pair.value().consumer.receive(Milliseconds{500}));
    EXPECT_NE(std::find(logs.begin(), logs.end(),
                        "{\"event\":\"idr_recovered\",\"source\":\"producer\",\"latency_ms\":120,\"episode_requests\":1,\"total_requests\":1}"),
              logs.end());
}

TEST(WiredReceiver, IdrRecoveryCoordinatorHoldsCooldownAcrossEpisodesAndInterleavedDbus) {
    auto steady_now = std::chrono::steady_clock::time_point{std::chrono::seconds{10}};
    std::size_t requests = 0;
    std::vector<std::string> logs;
    VideoOutlet outlet{[&](const std::string& line) { logs.push_back(line); }};
    outlet.set_idr_recovery({
        [] { return true; },
        [&requests]() -> aa::core::Result<void> { ++requests; return {}; },
        [&steady_now] { return steady_now; },
    });

    auto pair = videotest::make_pair({});
    ASSERT_TRUE(pair);
    outlet.install(std::move(pair.value().producer));

    std::vector<std::byte> idr_bytes(10, std::byte{0});
    idr_bytes.insert(idr_bytes.end(), wiredtest::kVideoIdr.begin(), wiredtest::kVideoIdr.end());

    // Episode 1: D-Bus request triggers at t=10.000s, IDR recovers at t=10.050s.
    {
        const auto res = outlet.request_idr_external("consumer_ipc");
        ASSERT_TRUE(res);
        EXPECT_TRUE(res.value());
    }
    EXPECT_EQ(requests, 1u);
    steady_now += std::chrono::milliseconds{50};
    ASSERT_TRUE(outlet.on_message({{p::ChannelRole::video, 1, {100}}, idr_bytes}));
    ASSERT_TRUE(pair.value().consumer.receive(Milliseconds{500}));
    EXPECT_NE(std::find(logs.begin(), logs.end(),
                        "{\"event\":\"idr_recovered\",\"source\":\"producer\",\"latency_ms\":50,\"episode_requests\":1,\"total_requests\":1}"),
              logs.end());

    // Episode 2: Interleaved D-Bus RequestIdrRecovery at t=10.100s (100 ms since last request < 250 ms) is suppressed.
    steady_now += std::chrono::milliseconds{50};
    {
        const auto res = outlet.request_idr_external("consumer_ipc");
        ASSERT_TRUE(res);
        EXPECT_FALSE(res.value());
    }
    EXPECT_EQ(requests, 1u);

    // At t=10.250s (250 ms since last request), the new wait succeeds.
    steady_now += std::chrono::milliseconds{150};
    {
        const auto res = outlet.request_idr_external("consumer_ipc");
        ASSERT_TRUE(res);
        EXPECT_TRUE(res.value());
    }
    EXPECT_EQ(requests, 2u);

    steady_now += std::chrono::milliseconds{40};
    ASSERT_TRUE(outlet.on_message({{p::ChannelRole::video, 2, {200}}, idr_bytes}));
    ASSERT_TRUE(pair.value().consumer.receive(Milliseconds{500}));
    EXPECT_NE(std::find(logs.begin(), logs.end(),
                        "{\"event\":\"idr_recovered\",\"source\":\"producer\",\"latency_ms\":190,\"episode_requests\":1,\"total_requests\":2}"),
              logs.end());
}

TEST(WiredReceiver, VideoOutletEscalatesOrderAndEnforcesTransitionCooldown) {
    aa::session::test::MapTrustStore trust;
    const aa::trust::PhoneIdentity phone{"idr-escalation-phone"};
    trust.set(phone, aa::trust::Decision::approved);
    aa::session::test::ManualClock clock;
    wiredtest::CaptureSink capture;
    aa::diagnostics::Diagnostics diagnostics{capture};
    wiredtest::ScriptedTransport transport;
    auto steady_now = std::chrono::steady_clock::time_point{std::chrono::seconds{100}};

    std::vector<std::string> logs;
    VideoOutlet outlet{[&](const std::string& line) { logs.push_back(line); }};
    auto pair = videotest::make_pair({});
    ASSERT_TRUE(pair);
    outlet.install(std::move(pair.value().producer));

    aa::app::WiredSession session{{trust, clock, diagnostics}};
    ASSERT_TRUE(session.configure(wiredtest::golden_services()));
    ASSERT_TRUE(session.register_av_sink(p::ChannelRole::video, outlet));
    outlet.set_idr_recovery({
        [&session] { return session.video_projecting(); },
        [&session] { return session.request_video_idr(); },
        [&steady_now] { return steady_now; },
        [&session](bool focus_transition) { return session.request_video_idr(focus_transition); },
        aa::ipc::IdrRecoveryStrategy::auto_escalate,
    });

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

    const auto receive = [&](std::vector<std::byte> payload) -> aa::core::Result<bool> {
        auto frames = tr::encode_message({99, tr::MessageKind::specific, std::move(payload)},
                                         tr::Encryption::encrypted, cipher);
        if (!frames) { return frames.error(); }
        aa::core::Result<bool> polled{false};
        for (auto& frame : frames.value()) {
            transport.push_inbound(std::move(frame));
            polled = session.poll_transport();
            if (!polled) { return polled.error(); }
        }
        return polled;
    };
    ASSERT_TRUE(receive(p::encode(p::AvSinkSetup{p::AvSinkCodec::h264}).value()));
    ASSERT_TRUE(receive(p::encode(p::AvSinkStart{1, 0}).value()));
    ASSERT_TRUE(session.apply(aa::session::Event::negotiation_succeeded));
    ASSERT_TRUE(session.video_projecting());

    const auto decode_focus_notifications_since = [&](std::size_t start_idx) {
        std::vector<p::VideoFocusMode> modes;
        const auto n_proj = p::encode(p::VideoFocusNotification{p::VideoFocusMode::projected, true}).value();
        const auto n_nat = p::encode(p::VideoFocusNotification{p::VideoFocusMode::native, true}).value();
        const auto n_no_inp = p::encode(p::VideoFocusNotification{p::VideoFocusMode::projected_no_input_focus, true}).value();
        for (std::size_t i = start_idx; i < transport.sent_count(); ++i) {
            const auto frame = tr::decode_frame(transport.sent_frames()[i]);
            if (frame && frame.value().header.channel == 99 &&
                frame.value().header.encryption == tr::Encryption::encrypted) {
                const auto opened = cipher->open(frame.value().payload);
                if (opened && opened.value() == n_proj) { modes.push_back(p::VideoFocusMode::projected); }
                else if (opened && opened.value() == n_nat) { modes.push_back(p::VideoFocusMode::native); }
                else if (opened && opened.value() == n_no_inp) { modes.push_back(p::VideoFocusMode::projected_no_input_focus); }
            }
        }
        return modes;
    };

    const std::size_t mark0 = transport.sent_count();
    {
        const auto r1 = outlet.request_idr_external("consumer_ipc"); // t=0: nudge #1
        ASSERT_TRUE(r1); EXPECT_TRUE(r1.value());
        steady_now += aa::ipc::kIdrRequestMinInterval;
        const auto r2 = outlet.request_idr_external("consumer_ipc"); // t=250ms: nudge #2
        ASSERT_TRUE(r2); EXPECT_TRUE(r2.value());
        steady_now += aa::ipc::kIdrRequestMinInterval;
        const auto r3 = outlet.request_idr_external("consumer_ipc"); // t=500ms: nudge #3
        ASSERT_TRUE(r3); EXPECT_TRUE(r3.value());
    }
    EXPECT_EQ(decode_focus_notifications_since(mark0),
              (std::vector<p::VideoFocusMode>{p::VideoFocusMode::projected,
                                              p::VideoFocusMode::projected,
                                              p::VideoFocusMode::projected}));
    EXPECT_EQ(std::count_if(logs.begin(), logs.end(), [](const std::string& s) {
        return s.find("\"event\":\"idr_escalated\"") != std::string::npos;
    }), 0);

    // t=750ms (max nudges reached): escalates to native -> projected focus transition.
    steady_now += aa::ipc::kIdrRequestMinInterval;
    const std::size_t mark_esc = transport.sent_count();
    {
        const auto res = outlet.request_idr_external("consumer_ipc");
        ASSERT_TRUE(res);
        EXPECT_TRUE(res.value());
    }
    EXPECT_EQ(decode_focus_notifications_since(mark_esc),
              (std::vector<p::VideoFocusMode>{p::VideoFocusMode::native,
                                              p::VideoFocusMode::projected}));
    EXPECT_NE(std::find(logs.begin(), logs.end(),
                        "{\"event\":\"idr_escalated\",\"source\":\"producer\",\"step\":\"focus_transition\",\"reason\":\"consumer_ipc\",\"episode_requests\":4,\"total_requests\":4}"),
              logs.end());

    // Inside kIdrTransitionCooldown (5000 ms), subsequent requests fall back to cheap nudge without repeating transition.
    steady_now += std::chrono::milliseconds{1000};
    const std::size_t mark_cool = transport.sent_count();
    {
        const auto res = outlet.request_idr_external("consumer_ipc");
        ASSERT_TRUE(res);
        EXPECT_TRUE(res.value());
    }
    EXPECT_EQ(decode_focus_notifications_since(mark_cool),
              (std::vector<p::VideoFocusMode>{p::VideoFocusMode::projected}));
    EXPECT_EQ(std::count_if(logs.begin(), logs.end(), [](const std::string& s) {
        return s.find("\"event\":\"idr_escalated\"") != std::string::npos;
    }), 1);

    // After kIdrTransitionCooldown elapses since t=750ms (+4000ms here -> +5000ms total), transition runs again.
    steady_now += std::chrono::milliseconds{4000};
    const std::size_t mark_esc2 = transport.sent_count();
    {
        const auto res = outlet.request_idr_external("consumer_ipc");
        ASSERT_TRUE(res);
        EXPECT_TRUE(res.value());
    }
    EXPECT_EQ(decode_focus_notifications_since(mark_esc2),
              (std::vector<p::VideoFocusMode>{p::VideoFocusMode::native,
                                              p::VideoFocusMode::projected}));
    EXPECT_EQ(std::count_if(logs.begin(), logs.end(), [](const std::string& s) {
        return s.find("\"event\":\"idr_escalated\"") != std::string::npos;
    }), 2);

    // Apply now (#221): a live path switch asked inside the cooldown sends
    // nothing yet (no nudge) but stays owed; service_pending() alone sends the
    // focus transition once the cooldown allows, with no further request.
    steady_now += std::chrono::milliseconds{1000};
    const std::size_t mark_forced = transport.sent_count();
    {
        const auto res = outlet.request_idr_forced("settings_apply");
        ASSERT_TRUE(res);
        EXPECT_FALSE(res.value());
    }
    ASSERT_TRUE(outlet.service_pending());
    EXPECT_TRUE(decode_focus_notifications_since(mark_forced).empty());
    steady_now += std::chrono::milliseconds{4000};
    ASSERT_TRUE(outlet.service_pending());
    EXPECT_EQ(decode_focus_notifications_since(mark_forced),
              (std::vector<p::VideoFocusMode>{p::VideoFocusMode::native,
                                              p::VideoFocusMode::projected}));
    ASSERT_TRUE(outlet.service_pending());
    EXPECT_EQ(decode_focus_notifications_since(mark_forced).size(), 2u);
}

TEST(WiredReceiver, VideoOutletPartialFocusRestoreFailureFailsSessionAndPreservesSnapshot) {
    for (const auto initial_mode :
         {p::VideoFocusMode::projected, p::VideoFocusMode::projected_no_input_focus}) {
        SCOPED_TRACE(initial_mode == p::VideoFocusMode::projected ? "projected" : "projected_no_input_focus");
        aa::session::test::MapTrustStore trust;
        const aa::trust::PhoneIdentity phone{"idr-restore-fail-phone"};
        trust.set(phone, aa::trust::Decision::approved);
        aa::session::test::ManualClock clock;
        wiredtest::CaptureSink capture;
        aa::diagnostics::Diagnostics diagnostics{capture};
        wiredtest::ScriptedTransport transport;
        auto steady_now = std::chrono::steady_clock::time_point{std::chrono::seconds{200}};

        std::vector<std::string> logs;
        VideoOutlet outlet{[&](const std::string& line) { logs.push_back(line); }};
        auto pair = videotest::make_pair({});
        ASSERT_TRUE(pair);
        outlet.install(std::move(pair.value().producer));

        aa::app::WiredSession session{{trust, clock, diagnostics}};
        ASSERT_TRUE(session.configure(wiredtest::golden_services()));
        ASSERT_TRUE(session.register_av_sink(p::ChannelRole::video, outlet));
        outlet.set_idr_recovery({
            [&session] { return session.video_projecting(); },
            [&session] { return session.request_video_idr(); },
            [&steady_now] { return steady_now; },
            [&session](bool focus_transition) { return session.request_video_idr(focus_transition); },
            aa::ipc::IdrRecoveryStrategy::auto_escalate,
        });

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

        const auto receive = [&](std::vector<std::byte> payload) -> aa::core::Result<bool> {
            auto frames = tr::encode_message({99, tr::MessageKind::specific, std::move(payload)},
                                             tr::Encryption::encrypted, cipher);
            if (!frames) { return frames.error(); }
            aa::core::Result<bool> polled{false};
            for (auto& frame : frames.value()) {
                transport.push_inbound(std::move(frame));
                polled = session.poll_transport();
                if (!polled) { return polled.error(); }
            }
            return polled;
        };
        ASSERT_TRUE(receive(p::encode(p::AvSinkSetup{p::AvSinkCodec::h264}).value()));
        ASSERT_TRUE(receive(p::encode(p::AvSinkStart{1, 0}).value()));
        if (initial_mode == p::VideoFocusMode::projected_no_input_focus) {
            ASSERT_TRUE(receive(p::encode(p::VideoFocusRequest{initial_mode}).value()));
        }
        ASSERT_TRUE(session.apply(aa::session::Event::negotiation_succeeded));
        ASSERT_TRUE(session.video_projecting());
        EXPECT_EQ(session.state(), aa::session::State::active);

        // Escalate through 3 nudges (t=0, 250ms, 500ms).
        for (int i = 0; i < 3; ++i) {
            const auto res = outlet.request_idr_external("consumer_ipc");
            ASSERT_TRUE(res);
            EXPECT_TRUE(res.value());
            steady_now += aa::ipc::kIdrRequestMinInterval;
        }

        // First-send failure when trying focus_transition leaves session active and rolls back snapshot.
        transport.fail_send_at(transport.sent_count());
        const auto first_fail = outlet.request_idr_external("consumer_ipc");
        ASSERT_FALSE(first_fail);
        EXPECT_EQ(first_fail.error().code(), aa::ErrorCode::transport_io);
        EXPECT_EQ(session.state(), aa::session::State::active);
        EXPECT_FALSE(session.failure());
        EXPECT_TRUE(session.video_projecting());
        EXPECT_FALSE(outlet.idr_snapshot().escalated);
        EXPECT_EQ(outlet.idr_snapshot().episode_requests, 3u);
        EXPECT_FALSE(outlet.idr_snapshot().last_transition_at.has_value());

        // Failure starts retry backoff; immediate retry is throttled, then after kIdrRequestMinInterval
        // the second-send failure after native succeeds fails session and preserves snapshot.
        const auto throttled = outlet.request_idr_external("consumer_ipc");
        ASSERT_TRUE(throttled);
        EXPECT_FALSE(throttled.value());
        steady_now += aa::ipc::kIdrRequestMinInterval;
        const std::size_t before_partial = transport.sent_count();
        transport.fail_send_at(before_partial + 1); // 1st send (native) succeeds; 2nd send (restore) fails.
        const auto partial_fail = outlet.request_idr_external("consumer_ipc");
        ASSERT_FALSE(partial_fail);
        EXPECT_EQ(partial_fail.error().code(), aa::ErrorCode::channel_focus_restore_failed);

        EXPECT_EQ(session.state(), aa::session::State::failed);
        ASSERT_TRUE(session.failure().has_value());
        EXPECT_EQ(session.failure()->code(), aa::ErrorCode::channel_focus_restore_failed);
        EXPECT_TRUE(session.token().stop_requested());
        EXPECT_GE(transport.close_calls(), 1);
        EXPECT_FALSE(transport.is_open());
        EXPECT_FALSE(session.video_projecting());
        EXPECT_EQ(transport.sent_count(), before_partial + 1);
        EXPECT_TRUE(capture.contains("\"to_state\":\"failed\""));
        EXPECT_TRUE(capture.contains("\"error_code\":406"));
        EXPECT_NE(std::find(logs.begin(), logs.end(),
                            aa::ipc::idr_transition_failed_json(
                                "producer", "restore_focus", "consumer_ipc", 4, 4,
                                "channel_focus_restore_failed")),
                  logs.end());

        const auto snap = outlet.idr_snapshot();
        EXPECT_TRUE(snap.escalated);
        EXPECT_EQ(snap.episode_requests, 4u);
        EXPECT_EQ(snap.total_requests, 4u);
        EXPECT_EQ(snap.last_request_at, steady_now);
        EXPECT_EQ(snap.last_transition_at, steady_now);

        // Retrying later never replays native.
        transport.fail_send_at(std::nullopt);
        const auto sent_after = transport.sent_count();
        steady_now += aa::ipc::kIdrTransitionCooldown;
        const auto after = outlet.request_idr_external("consumer_ipc");
        ASSERT_TRUE(after);
        EXPECT_FALSE(after.value());
        EXPECT_EQ(transport.sent_count(), sent_after);
    }
}

TEST(WiredReceiver, VideoOutletOnMessagePropagatesPartialFocusRestoreFailure) {
    aa::session::test::MapTrustStore trust;
    const aa::trust::PhoneIdentity phone{"idr-msg-fail-phone"};
    trust.set(phone, aa::trust::Decision::approved);
    aa::session::test::ManualClock clock;
    wiredtest::CaptureSink capture;
    aa::diagnostics::Diagnostics diagnostics{capture};
    wiredtest::ScriptedTransport transport;
    auto steady_now = std::chrono::steady_clock::time_point{std::chrono::seconds{300}};

    std::vector<std::string> logs;
    VideoOutlet outlet{[&](const std::string& line) { logs.push_back(line); }};
    auto pair = videotest::make_pair({});
    ASSERT_TRUE(pair);
    const int producer_fd = pair.value().producer.native_handle();
    const int consumer_fd = pair.value().consumer.native_handle();
    outlet.install(std::move(pair.value().producer));

    aa::app::WiredSession session{{trust, clock, diagnostics}};
    ASSERT_TRUE(session.configure(wiredtest::golden_services()));
    ASSERT_TRUE(session.register_av_sink(p::ChannelRole::video, outlet));
    outlet.set_idr_recovery({
        [&session] { return session.video_projecting(); },
        [&session] { return session.request_video_idr(); },
        [&steady_now] { return steady_now; },
        [&session](bool focus_transition) { return session.request_video_idr(focus_transition); },
        aa::ipc::IdrRecoveryStrategy::auto_escalate,
    });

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

    const auto receive = [&](std::vector<std::byte> payload) -> aa::core::Result<bool> {
        auto frames = tr::encode_message({99, tr::MessageKind::specific, std::move(payload)},
                                         tr::Encryption::encrypted, cipher);
        if (!frames) { return frames.error(); }
        aa::core::Result<bool> polled{false};
        for (auto& frame : frames.value()) {
            transport.push_inbound(std::move(frame));
            polled = session.poll_transport();
            if (!polled) { return polled.error(); }
        }
        return polled;
    };
    ASSERT_TRUE(receive(p::encode(p::AvSinkSetup{p::AvSinkCodec::h264}).value()));
    ASSERT_TRUE(receive(p::encode(p::AvSinkStart{1, 0}).value()));
    ASSERT_TRUE(session.apply(aa::session::Event::negotiation_succeeded));
    ASSERT_TRUE(session.video_projecting());

    // Initial IDR establishes profile and runs configure_buffer_locked before shrinking buffers.
    auto idr_payload = std::vector<std::byte>(10, std::byte{0});
    idr_payload.insert(idr_payload.end(), wiredtest::kVideoIdr.begin(), wiredtest::kVideoIdr.end());
    ASSERT_TRUE(receive(idr_payload));
    ASSERT_TRUE(pair.value().consumer.receive(Milliseconds{500}));

    const int tiny_buf = 32768;
    ASSERT_EQ(::setsockopt(producer_fd, SOL_SOCKET, SO_SNDBUF, &tiny_buf, sizeof(tiny_buf)), 0);
    ASSERT_EQ(::setsockopt(consumer_fd, SOL_SOCKET, SO_RCVBUF, &tiny_buf, sizeof(tiny_buf)), 0);

    // Saturate the tiny UNIX socket buffer with non-IDR packets so nudge #1..#3 fire via
    // on_message(), guaranteeing the buffer is already full before the escalated step.
    std::vector<std::byte> big_non_idr(10 + 16384, std::byte{0x41});
    big_non_idr[0] = big_non_idr[1] = std::byte{0};
    big_non_idr[10] = std::byte{0x00};
    big_non_idr[11] = std::byte{0x00};
    big_non_idr[12] = std::byte{0x01};
    big_non_idr[13] = std::byte{0x41};
    bool saturated = false;
    for (int i = 0; i < 64; ++i) {
        ASSERT_TRUE(receive(big_non_idr));
        if (outlet.idr_snapshot().episode_requests >= 1u) {
            saturated = true;
            break;
        }
    }
    ASSERT_TRUE(saturated);
    for (int nudge = 2; nudge <= 3; ++nudge) {
        steady_now += aa::ipc::kIdrRequestMinInterval;
        ASSERT_TRUE(receive(big_non_idr));
        EXPECT_EQ(outlet.idr_snapshot().episode_requests, static_cast<std::size_t>(nudge));
    }

    // Next drop escalates to focus_transition inside on_message(); fail the restore send
    // (2nd send after native) and verify channel_focus_restore_failed fails the session.
    steady_now += aa::ipc::kIdrRequestMinInterval;
    const std::size_t before_esc = transport.sent_count();
    transport.fail_send_at(before_esc + 1);
    const auto polled = receive(big_non_idr);
    ASSERT_FALSE(polled);
    EXPECT_EQ(polled.error().code(), aa::ErrorCode::channel_focus_restore_failed);
    EXPECT_EQ(session.state(), aa::session::State::failed);
    ASSERT_TRUE(session.failure().has_value());
    EXPECT_EQ(session.failure()->code(), aa::ErrorCode::channel_focus_restore_failed);
    EXPECT_EQ(transport.sent_count(), before_esc + 1);
    EXPECT_NE(std::find(logs.begin(), logs.end(),
                        aa::ipc::idr_transition_failed_json(
                            "producer", "restore_focus", "waiting_idr", 4, 4,
                            "channel_focus_restore_failed")),
              logs.end());
}

TEST(WiredReceiver, IdrRecoveryStrategyParserAndModes) {
    using aa::ipc::IdrRecoveryCoordinator;
    using aa::ipc::IdrRecoveryStep;
    using aa::ipc::IdrRecoveryStrategy;
    using aa::ipc::parse_idr_recovery_strategy;

    IdrRecoveryStrategy parsed{};
    EXPECT_TRUE(parse_idr_recovery_strategy("auto", parsed));
    EXPECT_EQ(parsed, IdrRecoveryStrategy::auto_escalate);
    EXPECT_TRUE(parse_idr_recovery_strategy("nudge", parsed));
    EXPECT_EQ(parsed, IdrRecoveryStrategy::nudge);
    EXPECT_TRUE(parse_idr_recovery_strategy("transition", parsed));
    EXPECT_EQ(parsed, IdrRecoveryStrategy::transition);
    EXPECT_FALSE(parse_idr_recovery_strategy("invalid", parsed));

    const auto t0 = std::chrono::steady_clock::time_point{std::chrono::seconds{1}};
    IdrRecoveryCoordinator nudge_only{IdrRecoveryCoordinator::Config{
        aa::ipc::kIdrRequestMinInterval, aa::ipc::kIdrEscalationDelay,
        aa::ipc::kIdrEscalationMaxNudges, aa::ipc::kIdrTransitionCooldown,
        IdrRecoveryStrategy::nudge}};
    nudge_only.begin_wait(t0);
    EXPECT_EQ(nudge_only.try_request_step(t0, true), IdrRecoveryStep::nudge);
    EXPECT_EQ(nudge_only.try_request_step(t0 + std::chrono::seconds{10}, true),
              IdrRecoveryStep::nudge);

    IdrRecoveryCoordinator trans_only{IdrRecoveryCoordinator::Config{
        aa::ipc::kIdrRequestMinInterval, aa::ipc::kIdrEscalationDelay,
        aa::ipc::kIdrEscalationMaxNudges, aa::ipc::kIdrTransitionCooldown,
        IdrRecoveryStrategy::transition}};
    trans_only.begin_wait(t0);
    EXPECT_EQ(trans_only.try_request_step(t0, true), IdrRecoveryStep::focus_transition);
    EXPECT_EQ(trans_only.try_request_step(t0 + std::chrono::seconds{1}, true),
              IdrRecoveryStep::none);
    EXPECT_EQ(trans_only.try_request_step(t0 + aa::ipc::kIdrTransitionCooldown, true),
              IdrRecoveryStep::focus_transition);
}

TEST(WiredReceiver, IdrRecoveryForcedTransitionForALivePathSwitch) {
    using aa::ipc::IdrRecoveryCoordinator;
    using aa::ipc::IdrRecoveryStep;
    using aa::ipc::IdrRecoveryStrategy;
    const auto t0 = std::chrono::steady_clock::time_point{std::chrono::seconds{1}};
    // Apply now (#221): even the nudge-only strategy sends one transition.
    IdrRecoveryCoordinator coord{IdrRecoveryCoordinator::Config{
        aa::ipc::kIdrRequestMinInterval, aa::ipc::kIdrEscalationDelay,
        aa::ipc::kIdrEscalationMaxNudges, aa::ipc::kIdrTransitionCooldown,
        IdrRecoveryStrategy::nudge}};
    coord.begin_wait(t0);
    coord.force_transition();
    EXPECT_EQ(coord.try_request_step(t0, true), IdrRecoveryStep::focus_transition);
    EXPECT_FALSE(coord.transition_forced());
    // Inside the cooldown a forced request waits (no nudge) and stays owed,
    // then transitions once the cooldown allows.
    coord.force_transition();
    EXPECT_EQ(coord.try_request_step(t0 + std::chrono::seconds{1}, true), IdrRecoveryStep::none);
    EXPECT_TRUE(coord.transition_forced());
    EXPECT_TRUE(coord.forced_transition_owed());
    EXPECT_EQ(coord.try_request_step(t0 + aa::ipc::kIdrTransitionCooldown, true),
              IdrRecoveryStep::focus_transition);
    EXPECT_FALSE(coord.forced_transition_owed());
    // A forced transition whose send failed is owed again.
    coord.force_transition();
    const auto t1 = t0 + 2 * aa::ipc::kIdrTransitionCooldown;
    EXPECT_EQ(coord.try_request_step(t1, true), IdrRecoveryStep::focus_transition);
    coord.note_request_failed(t1);
    EXPECT_TRUE(coord.forced_transition_owed());
    EXPECT_EQ(coord.try_request_step(t1 + std::chrono::seconds{1}, true), IdrRecoveryStep::focus_transition);
    // A delivered keyframe or a reset drops it.
    coord.force_transition();
    static_cast<void>(coord.on_idr_delivered(t0 + std::chrono::seconds{6}));
    EXPECT_FALSE(coord.transition_forced());
    coord.force_transition();
    coord.reset();
    EXPECT_FALSE(coord.transition_forced());
}

TEST(WiredReceiver, IdrRecoveryCoordinatorHoldsCooldownThroughIdrDeliveredAndReset) {
    using aa::ipc::IdrRecoveryCoordinator;
    using aa::ipc::IdrRecoveryStep;
    using aa::ipc::IdrRecoveryStrategy;

    const auto t0 = std::chrono::steady_clock::time_point{std::chrono::seconds{50}};
    IdrRecoveryCoordinator coord{IdrRecoveryCoordinator::Config{
        aa::ipc::kIdrRequestMinInterval,
        aa::ipc::kIdrEscalationDelay,
        aa::ipc::kIdrEscalationMaxNudges,
        aa::ipc::kIdrTransitionCooldown,
        IdrRecoveryStrategy::auto_escalate}};

    // Episode 1 escalates to focus_transition at t_trans = t0 + 750ms.
    coord.begin_wait(t0);
    for (int i = 0; i < 3; ++i) {
        EXPECT_EQ(coord.try_request_step(t0 + i * aa::ipc::kIdrRequestMinInterval, true),
                  IdrRecoveryStep::nudge);
    }
    const auto t_trans1 = t0 + 3 * aa::ipc::kIdrRequestMinInterval;
    EXPECT_EQ(coord.try_request_step(t_trans1, true), IdrRecoveryStep::focus_transition);

    // IDR is delivered during cooldown; Episode 2 starts and escalates before cooldown expires.
    const auto recovered = coord.on_idr_delivered(t_trans1 + std::chrono::milliseconds{200});
    EXPECT_TRUE(recovered.recovered);
    EXPECT_EQ(recovered.episode_requests, 4u);
    EXPECT_EQ(recovered.total_requests, 4u);
    const auto t_ep2 = t_trans1 + std::chrono::milliseconds{500};
    coord.begin_wait(t_ep2);
    for (int i = 0; i < 3; ++i) {
        EXPECT_EQ(coord.try_request_step(t_ep2 + i * aa::ipc::kIdrRequestMinInterval, true),
                  IdrRecoveryStep::nudge);
    }
    EXPECT_EQ(coord.try_request_step(
                  t_trans1 + aa::ipc::kIdrTransitionCooldown - aa::ipc::kIdrRequestMinInterval, true),
              IdrRecoveryStep::nudge);
    const auto t_trans2 = t_trans1 + aa::ipc::kIdrTransitionCooldown;
    EXPECT_EQ(coord.try_request_step(t_trans2, true), IdrRecoveryStep::focus_transition);

    // reset() during kIdrTransitionCooldown clears episode state without lifting cooldown.
    coord.reset();
    const auto t_ep3 = t_trans2 + aa::ipc::kIdrRequestMinInterval;
    coord.begin_wait(t_ep3);
    for (int i = 0; i < 3; ++i) {
        EXPECT_EQ(coord.try_request_step(t_ep3 + i * aa::ipc::kIdrRequestMinInterval, true),
                  IdrRecoveryStep::nudge);
    }
    EXPECT_EQ(coord.try_request_step(
                  t_trans2 + aa::ipc::kIdrTransitionCooldown - aa::ipc::kIdrRequestMinInterval, true),
              IdrRecoveryStep::nudge);
    EXPECT_EQ(coord.try_request_step(t_trans2 + aa::ipc::kIdrTransitionCooldown, true),
              IdrRecoveryStep::focus_transition);
}

TEST(WiredReceiver, IdrRecoveryCoordinatorBacksOffFailedRequestsWithoutCountingThem) {
    using aa::ipc::IdrRecoveryCoordinator;
    using aa::ipc::IdrRecoveryStep;
    using aa::ipc::IdrRecoveryStrategy;

    const auto t0 = std::chrono::steady_clock::time_point{std::chrono::seconds{60}};
    IdrRecoveryCoordinator coord{IdrRecoveryCoordinator::Config{
        aa::ipc::kIdrRequestMinInterval,
        aa::ipc::kIdrEscalationDelay,
        aa::ipc::kIdrEscalationMaxNudges,
        aa::ipc::kIdrTransitionCooldown,
        IdrRecoveryStrategy::auto_escalate}};

    coord.begin_wait(t0);
    ASSERT_EQ(coord.try_request_step(t0, true), IdrRecoveryStep::nudge);
    coord.note_request_failed(t0);

    // Counters and timestamps stay rolled back, while backoff blocks retries inside min_interval.
    EXPECT_EQ(coord.episode_requests(), 0u);
    EXPECT_EQ(coord.total_requests(), 0u);
    EXPECT_FALSE(coord.last_request_at().has_value());
    EXPECT_FALSE(coord.last_transition_at().has_value());
    EXPECT_FALSE(coord.escalated());
    EXPECT_EQ(coord.consecutive_failures(), 1u);
    EXPECT_EQ(coord.try_request_step(t0 + std::chrono::milliseconds{249}, true),
              IdrRecoveryStep::none);

    // After 250 ms, next attempt runs; a second failure doubles backoff to 500 ms (capped at 2000 ms).
    const auto t1 = t0 + aa::ipc::kIdrRequestMinInterval;
    ASSERT_EQ(coord.try_request_step(t1, true), IdrRecoveryStep::nudge);
    coord.note_request_failed(t1);
    EXPECT_EQ(coord.episode_requests(), 0u);
    EXPECT_EQ(coord.total_requests(), 0u);
    EXPECT_EQ(coord.consecutive_failures(), 2u);
    EXPECT_EQ(coord.try_request_step(t1 + std::chrono::milliseconds{499}, true),
              IdrRecoveryStep::none);

    // A successful request at t2 clears the failure backoff (next failure starts at 250 ms again).
    const auto t2 = t1 + std::chrono::milliseconds{500};
    ASSERT_EQ(coord.try_request_step(t2, true), IdrRecoveryStep::nudge);
    EXPECT_EQ(coord.consecutive_failures(), 0u);
    EXPECT_FALSE(coord.retry_after().has_value());
    EXPECT_EQ(coord.episode_requests(), 1u);
    EXPECT_EQ(coord.total_requests(), 1u);

    const auto t3 = t2 + aa::ipc::kIdrRequestMinInterval;
    ASSERT_EQ(coord.try_request_step(t3, true), IdrRecoveryStep::nudge);
    coord.note_request_failed(t3);
    EXPECT_EQ(coord.consecutive_failures(), 1u);
    EXPECT_EQ(coord.episode_requests(), 1u);
    EXPECT_EQ(coord.total_requests(), 1u);

    // on_idr_delivered() clears failure backoff immediately for a subsequent episode.
    const auto delivered = coord.on_idr_delivered(t3 + std::chrono::milliseconds{10});
    EXPECT_TRUE(delivered.recovered);
    EXPECT_EQ(delivered.episode_requests, 1u);
    EXPECT_EQ(delivered.total_requests, 1u);
    EXPECT_EQ(coord.consecutive_failures(), 0u);
    EXPECT_FALSE(coord.retry_after().has_value());
    // t3 + 20 ms is 270 ms after t2 (>= min_interval), and only succeeds because
    // on_idr_delivered cleared the t3 failure backoff (which would have held until t3 + 250 ms).
    const auto t4 = t3 + std::chrono::milliseconds{20};
    coord.begin_wait(t4);
    EXPECT_EQ(coord.try_request_step(t4, true), IdrRecoveryStep::nudge);

    // reset() also clears failure backoff even before retry_after expires.
    const auto t5 = t4 + aa::ipc::kIdrRequestMinInterval;
    ASSERT_EQ(coord.try_request_step(t5, true), IdrRecoveryStep::nudge);
    coord.note_request_failed(t5);
    EXPECT_EQ(coord.consecutive_failures(), 1u);
    EXPECT_EQ(coord.try_request_step(t5 + std::chrono::milliseconds{10}, true),
              IdrRecoveryStep::none);
    coord.reset();
    EXPECT_EQ(coord.consecutive_failures(), 0u);
    EXPECT_FALSE(coord.retry_after().has_value());
    coord.begin_wait(t5 + std::chrono::milliseconds{10});
    EXPECT_EQ(coord.try_request_step(t5 + std::chrono::milliseconds{10}, true),
              IdrRecoveryStep::nudge);

    // Repeated failures cap exponential backoff at kIdrFailureBackoffCap (2000 ms) without escalating.
    coord.reset();
    auto t_cap = t5 + std::chrono::milliseconds{10} + aa::ipc::kIdrRequestMinInterval;
    coord.begin_wait(t_cap);
    using std::chrono::milliseconds;
    const milliseconds expected_delays[] = {milliseconds{250}, milliseconds{500}, milliseconds{1000},
                                            milliseconds{2000}, milliseconds{2000}, milliseconds{2000}};
    static_assert(aa::ipc::kIdrFailureBackoffCap == milliseconds{2000});
    for (const auto expected : expected_delays) {
        ASSERT_EQ(coord.try_request_step(t_cap, true), IdrRecoveryStep::nudge);
        coord.note_request_failed(t_cap);
        ASSERT_TRUE(coord.retry_after().has_value());
        EXPECT_EQ(std::chrono::duration_cast<milliseconds>(*coord.retry_after() - t_cap), expected);
        EXPECT_EQ(coord.episode_requests(), 0u);
        EXPECT_EQ(coord.try_request_step(*coord.retry_after() - milliseconds{1}, true),
                  IdrRecoveryStep::none);
        t_cap = *coord.retry_after();
    }
    EXPECT_EQ(coord.total_requests(), 3u);
}

TEST(WiredReceiver, VideoOutletSuppressesIdrRequestsWhenNotProjecting) {
    auto steady_now = std::chrono::steady_clock::time_point{std::chrono::seconds{5}};
    bool projecting = false;
    std::size_t requests = 0;
    std::vector<std::string> logs;
    VideoOutlet outlet{[&](const std::string& line) { logs.push_back(line); }};
    outlet.set_idr_recovery({
        [&projecting] { return projecting; },
        [&requests]() -> aa::core::Result<void> { ++requests; return {}; },
        [&steady_now] { return steady_now; },
    });

    {
        const auto res = outlet.request_idr_external("consumer_ipc");
        ASSERT_TRUE(res);
        EXPECT_FALSE(res.value());
    }
    EXPECT_EQ(requests, 0u);
    EXPECT_TRUE(logs.empty());

    auto pair = videotest::make_pair({});
    ASSERT_TRUE(pair);
    const int tiny_buf = 8192;
    ASSERT_EQ(::setsockopt(pair.value().producer.native_handle(), SOL_SOCKET, SO_SNDBUF,
                           &tiny_buf, sizeof(tiny_buf)), 0);
    ASSERT_EQ(::setsockopt(pair.value().consumer.native_handle(), SOL_SOCKET, SO_RCVBUF,
                           &tiny_buf, sizeof(tiny_buf)), 0);
    outlet.install(std::move(pair.value().producer));

    std::vector<std::byte> non_idr(16384, std::byte{0x41});
    non_idr[0] = std::byte{0x00};
    non_idr[1] = std::byte{0x00};
    non_idr[2] = std::byte{0x01};
    non_idr[3] = std::byte{0x41};
    for (int i = 0; i < 64; ++i) {
        ASSERT_TRUE(outlet.on_message({{p::ChannelRole::video, static_cast<std::uint64_t>(i + 1), {100}}, non_idr}));
    }
    EXPECT_EQ(requests, 0u);

    projecting = true;
    {
        const auto res = outlet.request_idr_external("consumer_ipc");
        ASSERT_TRUE(res);
        EXPECT_TRUE(res.value());
    }
    EXPECT_EQ(requests, 1u);
    {
        const auto res = outlet.request_idr_external("consumer_ipc");
        ASSERT_TRUE(res);
        EXPECT_FALSE(res.value());
    }
    EXPECT_EQ(requests, 1u);

    steady_now += aa::ipc::kIdrRequestMinInterval;
    {
        const auto res = outlet.request_idr_external("consumer_ipc");
        ASSERT_TRUE(res);
        EXPECT_TRUE(res.value());
    }
    EXPECT_EQ(requests, 2u);
}

TEST(WiredReceiver, VideoOutletThrottlesFailedFocusNotificationAcrossDroppedAus) {
    auto steady_now = std::chrono::steady_clock::time_point{std::chrono::seconds{15}};
    std::size_t failed_hook_calls = 0;
    std::vector<std::string> logs;
    VideoOutlet outlet{[&](const std::string& line) { logs.push_back(line); }};
    outlet.set_idr_recovery({
        [] { return true; },
        [&failed_hook_calls]() -> aa::core::Result<void> {
            ++failed_hook_calls;
            return aa::Error{aa::ErrorCode::transport_io};
        },
        [&steady_now] { return steady_now; },
    });

    auto pair = videotest::make_pair({});
    ASSERT_TRUE(pair);
    const int tiny_buf = 32768;
    ASSERT_EQ(::setsockopt(pair.value().producer.native_handle(), SOL_SOCKET, SO_SNDBUF,
                           &tiny_buf, sizeof(tiny_buf)), 0);
    ASSERT_EQ(::setsockopt(pair.value().consumer.native_handle(), SOL_SOCKET, SO_RCVBUF,
                           &tiny_buf, sizeof(tiny_buf)), 0);
    outlet.install(std::move(pair.value().producer));

    // Send an initial IDR so VideoProducer leaves initial waiting_idr state before saturating.
    std::uint64_t ts = 100;
    ASSERT_TRUE(outlet.on_message({{p::ChannelRole::video, ++ts, {100}}, wiredtest::kVideoIdr}));
    ASSERT_TRUE(pair.value().consumer.receive(Milliseconds{500}));

    std::vector<std::byte> non_idr(16384, std::byte{0x41});
    non_idr[0] = std::byte{0x00};
    non_idr[1] = std::byte{0x00};
    non_idr[2] = std::byte{0x01};
    non_idr[3] = std::byte{0x41};

    // Saturate the tiny socket buffer so VideoOutlet enters dropped_backpressure / dropped_waiting_idr.
    bool saw_first_failure = false;
    for (int i = 0; i < 64; ++i) {
        ASSERT_TRUE(outlet.on_message({{p::ChannelRole::video, ++ts, {100}}, non_idr}));
        if (failed_hook_calls == 1u) {
            saw_first_failure = true;
            break;
        }
    }
    ASSERT_TRUE(saw_first_failure);
    EXPECT_EQ(outlet.idr_snapshot().episode_requests, 0u);
    EXPECT_EQ(outlet.idr_snapshot().total_requests, 0u);

    // Many dropped AUs within the 250 ms failure backoff must not invoke the hook again.
    for (int i = 0; i < 24; ++i) {
        steady_now += std::chrono::milliseconds{10};
        ASSERT_TRUE(outlet.on_message({{p::ChannelRole::video, ++ts, {100}}, non_idr}));
    }
    EXPECT_EQ(failed_hook_calls, 1u);
    EXPECT_EQ(outlet.idr_snapshot().episode_requests, 0u);
    EXPECT_EQ(outlet.idr_snapshot().total_requests, 0u);

    // Once the 250 ms failure backoff elapses (+10 ms -> 250 ms total), one more attempt runs.
    steady_now += std::chrono::milliseconds{10};
    ASSERT_TRUE(outlet.on_message({{p::ChannelRole::video, ++ts, {100}}, non_idr}));
    EXPECT_EQ(failed_hook_calls, 2u);
    EXPECT_EQ(outlet.idr_snapshot().episode_requests, 0u);
    EXPECT_EQ(outlet.idr_snapshot().total_requests, 0u);
}

// #90 review 5: the producer logs its own wait transition, so a stall where
// every IDR request fails (no idr_requested ever) still opens an episode.
TEST(WiredReceiver, VideoOutletLogsTheProducerWaitEvenWhenEveryIdrRequestFails) {
    auto steady_now = std::chrono::steady_clock::time_point{std::chrono::seconds{70}};
    std::size_t failed = 0;
    std::vector<std::string> logs;
    VideoOutlet outlet{[&](const std::string& line) { logs.push_back(line); }};
    outlet.set_idr_recovery({
        [] { return true; },
        {},
        [&steady_now] { return steady_now; },
        [&failed](bool) -> aa::core::Result<void> {
            ++failed;
            return aa::Error{aa::ErrorCode::transport_io};
        },
        aa::ipc::IdrRecoveryStrategy::auto_escalate,
    });
    const auto count = [&](const std::string& line) {
        return static_cast<std::size_t>(std::count(logs.begin(), logs.end(), line));
    };
    const std::string started =
        aa::ipc::idr_wait_started_json("producer", "waiting_idr");

    // The initial IDR passes before any consumer; the late consumer then only
    // sees P-frames, so the producer waits, and the request fails.
    std::vector<std::byte> idr_bytes(10, std::byte{0});
    idr_bytes.insert(idr_bytes.end(), wiredtest::kVideoIdr.begin(), wiredtest::kVideoIdr.end());
    ASSERT_TRUE(outlet.on_message({{p::ChannelRole::video, 1, {100}}, idr_bytes}));
    auto pair = videotest::make_pair({});
    ASSERT_TRUE(pair);
    outlet.install(std::move(pair.value().producer));
    std::vector<std::byte> p_frame(16, std::byte{0x41});
    p_frame[0] = std::byte{0x00};
    p_frame[1] = std::byte{0x00};
    p_frame[2] = std::byte{0x01};
    ASSERT_TRUE(outlet.on_message({{p::ChannelRole::video, 2, {200}}, p_frame}));
    ASSERT_EQ(failed, 1u);
    EXPECT_EQ(count(started), 1u);

    // Retries inside the same wait (and an external request) fail too: still
    // one transition record, and never a request record.
    for (int i = 0; i < 4; ++i) {
        steady_now += std::chrono::milliseconds{300};
        ASSERT_TRUE(outlet.on_message({{p::ChannelRole::video, 3u + static_cast<std::uint64_t>(i),
                                        {300}}, p_frame}));
    }
    steady_now += std::chrono::milliseconds{300};
    (void)outlet.request_idr_external("consumer_ipc");
    EXPECT_GT(failed, 1u);
    EXPECT_EQ(count(started), 1u);
    EXPECT_EQ(std::count_if(logs.begin(), logs.end(), [](const std::string& line) {
        return line.find("\"event\":\"idr_wait_started\"") != std::string::npos;
    }), 1);
    EXPECT_EQ(std::count_if(logs.begin(), logs.end(), [](const std::string& line) {
        return line.find("\"event\":\"idr_requested\"") != std::string::npos;
    }), 0);

    // Once recovered, the next wait (an external request) logs its own transition.
    ASSERT_TRUE(outlet.on_message({{p::ChannelRole::video, 20, {400}}, idr_bytes}));
    ASSERT_TRUE(pair.value().consumer.receive(Milliseconds{500}));
    steady_now += std::chrono::milliseconds{2000};
    (void)outlet.request_idr_external("consumer_ipc");
    EXPECT_EQ(count(aa::ipc::idr_wait_started_json("producer", "consumer_ipc")), 1u);
}

TEST(WiredReceiver, VideoSelectionWatchdogEmitsOnceAfterTimeoutAndResets) {
    using aa::ipc::kVideoSelectionWarningTimeout;
    using aa::ipc::VideoSelectionWatchdog;
    VideoSelectionWatchdog watchdog;
    auto t0 = std::chrono::steady_clock::time_point{std::chrono::seconds{1}};

    EXPECT_FALSE(watchdog.check(false, false, t0));
    EXPECT_FALSE(watchdog.check(true, false, t0));
    EXPECT_FALSE(watchdog.check(true, false, t0 + kVideoSelectionWarningTimeout - std::chrono::milliseconds{1}));
    EXPECT_TRUE(watchdog.check(true, false, t0 + kVideoSelectionWarningTimeout));
    EXPECT_TRUE(watchdog.warned());
    EXPECT_FALSE(watchdog.check(true, false, t0 + kVideoSelectionWarningTimeout + std::chrono::seconds{2}));

    // Selecting a profile resets the watchdog so a future session/relink starts clean.
    EXPECT_FALSE(watchdog.check(true, true, t0 + std::chrono::seconds{10}));
    EXPECT_FALSE(watchdog.warned());
    EXPECT_FALSE(watchdog.check(true, false, t0 + std::chrono::seconds{11}));
    EXPECT_TRUE(watchdog.check(true, false, t0 + std::chrono::seconds{11} + kVideoSelectionWarningTimeout));
}

namespace {

std::vector<std::byte> make_h265_au(bool idr, std::size_t payload_bytes, std::byte fill) {
    std::vector<std::byte> bytes(std::max<std::size_t>(payload_bytes, 6U), fill);
    bytes[0] = std::byte{0x00};
    bytes[1] = std::byte{0x00};
    bytes[2] = std::byte{0x01};
    // H.265 NAL header: IRAP IDR_W_RADL (type 19 -> 0x26) vs TRAIL_R P-frame (type 1 -> 0x02).
    bytes[3] = static_cast<std::byte>(idr ? 0x26U : 0x02U);
    bytes[4] = std::byte{0x01};
    return bytes;
}

std::vector<std::uint8_t> to_u8(const std::vector<std::byte>& src) {
    std::vector<std::uint8_t> out;
    out.reserve(src.size());
    for (const auto b : src) {
        out.push_back(std::to_integer<std::uint8_t>(b));
    }
    return out;
}

std::optional<aa::ipc::VideoAccessUnit> receive_complete_au(aa::ipc::VideoConsumer& consumer) {
    for (int i = 0; i < 64; ++i) {
        const auto step = consumer.receive(Milliseconds{500});
        if (!step) {
            return std::nullopt;
        }
        if (step.value() == aa::ipc::ReceiveStatus::complete) {
            return consumer.access_unit();
        }
    }
    return std::nullopt;
}

void drain_available_aus(aa::ipc::VideoConsumer& consumer,
                         std::vector<aa::ipc::VideoAccessUnit>& out) {
    for (;;) {
        const auto step = consumer.receive(Milliseconds{0});
        if (!step) {
            break;
        }
        if (step.value() == aa::ipc::ReceiveStatus::complete) {
            out.push_back(consumer.access_unit());
        }
    }
}

std::vector<std::byte> make_unique_h265_au(bool idr, std::size_t payload_bytes, std::uint8_t tag) {
    auto bytes = make_h265_au(idr, payload_bytes, std::byte{tag});
    for (std::size_t i = 5; i < bytes.size(); ++i) {
        bytes[i] = static_cast<std::byte>((tag + i * 17U) & 0xFFU);
    }
    return bytes;
}

} // namespace

TEST(WiredReceiver, VideoOutletHoldsTransientBackpressureAcrossLargeIdrAndSmallAusInOrder) {
    auto steady_now = std::chrono::steady_clock::time_point{std::chrono::seconds{100}};
    std::size_t idr_requests = 0;
    std::vector<std::string> logs;
    VideoOutlet outlet{[&](const std::string& line) { logs.push_back(line); }};
    outlet.set_idr_recovery({
        [] { return true; },
        [&idr_requests]() -> aa::core::Result<void> { ++idr_requests; return {}; },
        [&steady_now] { return steady_now; },
    });

    auto pair = videotest::make_pair({});
    ASSERT_TRUE(pair);

    // Trigger EAGAIN once on the 1st datagram after the large ~214 KB IDR, then accept.
    const auto profile = p::VideoProfile{2560, 1440, 60, p::VideoCodec::h265};
    const auto large_idr = make_h265_au(true, 214 * 1024, std::byte{0x61});
    const auto small_p1 = make_h265_au(false, 20 * 1024, std::byte{0x21});
    const auto small_p2 = make_h265_au(false, 24 * 1024, std::byte{0x31});

    const std::size_t idr_datagrams =
        (large_idr.size() + aa::ipc::kMaxDatagramPayload - 1) / aa::ipc::kMaxDatagramPayload;
    std::size_t call_index = 0;
    bool block_once = false;
    pair.value().producer.set_datagram_send_for_test(
        [&](int fd, const void* buf, std::size_t len, int flags, int& out_errno) -> std::ptrdiff_t {
            ++call_index;
            if (call_index == idr_datagrams + 1 && !block_once) {
                block_once = true;
                out_errno = EAGAIN;
                return -1;
            }
            const auto sent = ::send(fd, buf, len, flags);
            out_errno = (sent < 0) ? errno : 0;
            return sent;
        });

    outlet.install(std::move(pair.value().producer));

    p::MessageHeader hdr{p::ChannelRole::video, 1, {1'000'000}};
    hdr.video_profile = profile;
    hdr.video_session = 1;
    hdr.video_generation = 1;
    ASSERT_TRUE(outlet.on_message({hdr, large_idr}));
    EXPECT_FALSE(outlet.has_pending());

    // First small P-frame immediately after the IDR sees one EAGAIN and is held.
    steady_now += std::chrono::milliseconds{4};
    hdr.sequence = 2;
    hdr.timestamp = aa::core::Nanoseconds{16'666'667};
    ASSERT_TRUE(outlet.on_message({hdr, small_p1}));
    EXPECT_TRUE(block_once);
    EXPECT_TRUE(outlet.has_pending());
    EXPECT_EQ(outlet.pending_units(), 1U);
    EXPECT_EQ(outlet.pending_bytes(), small_p1.size());
    EXPECT_EQ(idr_requests, 0U);

    // Next small P-frame arrives 16 ms later: fake socket accepts again, so
    // P1 flushes cleanly ahead of P2, preserving strict AU order.
    steady_now += std::chrono::milliseconds{16};
    hdr.sequence = 3;
    hdr.timestamp = aa::core::Nanoseconds{33'333'334};
    ASSERT_TRUE(outlet.on_message({hdr, small_p2}));
    EXPECT_FALSE(outlet.has_pending());
    EXPECT_EQ(outlet.pending_units(), 0U);
    EXPECT_EQ(outlet.pending_bytes(), 0U);
    EXPECT_EQ(idr_requests, 0U);

    // Zero drops and zero waiting_idr transitions; hold + release telemetry emitted.
    EXPECT_EQ(std::count_if(logs.begin(), logs.end(), [](const std::string& s) {
        return s.find("\"event\":\"video_dropped\"") != std::string::npos;
    }), 0);
    EXPECT_NE(std::find_if(logs.begin(), logs.end(), [](const std::string& s) {
        return s.find("\"event\":\"video_backpressure_held\"") != std::string::npos &&
               s.find("\"held_units\":1") != std::string::npos;
    }), logs.end());
    EXPECT_NE(std::find_if(logs.begin(), logs.end(), [](const std::string& s) {
        return s.find("\"event\":\"video_backpressure_released\"") != std::string::npos &&
               s.find("\"age_ms\":16") != std::string::npos;
    }), logs.end());

    const auto rx_idr = receive_complete_au(pair.value().consumer);
    ASSERT_TRUE(rx_idr.has_value());
    EXPECT_EQ(rx_idr->frame, 1U);
    EXPECT_EQ(rx_idr->payload, to_u8(large_idr));

    const auto rx_p1 = receive_complete_au(pair.value().consumer);
    ASSERT_TRUE(rx_p1.has_value());
    EXPECT_EQ(rx_p1->frame, 2U);
    EXPECT_EQ(rx_p1->payload, to_u8(small_p1));

    const auto rx_p2 = receive_complete_au(pair.value().consumer);
    ASSERT_TRUE(rx_p2.has_value());
    EXPECT_EQ(rx_p2->frame, 3U);
    EXPECT_EQ(rx_p2->payload, to_u8(small_p2));

    EXPECT_FALSE(pair.value().consumer.waiting_idr());
    EXPECT_EQ(pair.value().consumer.rejected(), 0U);
    EXPECT_EQ(pair.value().consumer.suppressed(), 0U);
}

TEST(WiredReceiver, VideoOutletRealSocketShortGrantHoldsAndReleasesWithoutDrop) {
    auto steady_now = std::chrono::steady_clock::time_point{std::chrono::seconds{150}};
    std::size_t idr_requests = 0;
    std::vector<std::string> logs;
    VideoOutlet outlet{[&](const std::string& line) { logs.push_back(line); }};
    outlet.set_idr_recovery({
        [] { return true; },
        [&idr_requests]() -> aa::core::Result<void> { ++idr_requests; return {}; },
        [&steady_now] { return steady_now; },
    });

    auto pair = videotest::make_pair({});
    ASSERT_TRUE(pair);
    const int producer_fd = pair.value().producer.native_handle();
    const int consumer_fd = pair.value().consumer.native_handle();
    outlet.install(std::move(pair.value().producer));

    struct ExpectedFrame final {
        std::uint64_t frame{};
        bool idr{};
        std::vector<std::uint8_t> payload{};
    };
    std::vector<ExpectedFrame> expected;
    std::vector<aa::ipc::VideoAccessUnit> received;

    // Frame 1: small IDR establishes profile (configure_buffer_locked) and clears startup gate.
    const auto profile = p::VideoProfile{2560, 1440, 60, p::VideoCodec::h265};
    const auto initial_idr = make_unique_h265_au(true, 4 * 1024, 0x11U);
    p::MessageHeader hdr{p::ChannelRole::video, 1, {100}};
    hdr.video_profile = profile;
    hdr.video_session = 1;
    hdr.video_generation = 1;
    ASSERT_TRUE(outlet.on_message({hdr, initial_idr}));
    expected.push_back({1U, true, to_u8(initial_idr)});
    drain_available_aus(pair.value().consumer, received);
    ASSERT_EQ(received.size(), 1U);

    // Shrink socket buffers to simulate a Jetson wmem_max short grant, then send a large
    // recovery/refresh IDR (~128 KiB) that partially/mostly fills the short-granted socket,
    // followed by distinct P-frames until real kernel EAGAIN occurs.
    const int short_buf = 98304;
    ASSERT_EQ(::setsockopt(producer_fd, SOL_SOCKET, SO_SNDBUF, &short_buf, sizeof(short_buf)), 0);
    ASSERT_EQ(::setsockopt(consumer_fd, SOL_SOCKET, SO_RCVBUF, &short_buf, sizeof(short_buf)), 0);

    std::uint64_t seq = 2;
    const auto large_refresh_idr = make_unique_h265_au(true, 128 * 1024, 0x22U);
    hdr.sequence = seq;
    hdr.timestamp = aa::core::Nanoseconds{static_cast<std::int64_t>(seq) * 16'000'000};
    ASSERT_TRUE(outlet.on_message({hdr, large_refresh_idr}));
    expected.push_back({seq, true, to_u8(large_refresh_idr)});
    ++seq;

    for (unsigned i = 0; i < 32U && !outlet.has_pending(); ++i) {
        steady_now += std::chrono::milliseconds{4};
        const auto p_frame = make_unique_h265_au(false, 24 * 1024, static_cast<std::uint8_t>(0x30U + i));
        hdr.sequence = seq;
        hdr.timestamp = aa::core::Nanoseconds{static_cast<std::int64_t>(seq) * 16'000'000};
        ASSERT_TRUE(outlet.on_message({hdr, p_frame}));
        expected.push_back({seq, false, to_u8(p_frame)});
        ++seq;
    }
    ASSERT_TRUE(outlet.has_pending());
    // Queue one additional distinct P-frame while held to prove FIFO release across multiple units.
    {
        const auto extra_p = make_unique_h265_au(false, 16 * 1024, 0x7EU);
        hdr.sequence = seq;
        hdr.timestamp = aa::core::Nanoseconds{static_cast<std::int64_t>(seq) * 16'000'000};
        ASSERT_TRUE(outlet.on_message({hdr, extra_p}));
        expected.push_back({seq, false, to_u8(extra_p)});
        ++seq;
    }
    EXPECT_GE(outlet.pending_units(), 2U);
    EXPECT_EQ(idr_requests, 0U);

    // Scripted draining + injected clock service_pending() without any sleeps.
    for (int pump = 0; pump < 8; ++pump) {
        drain_available_aus(pair.value().consumer, received);
        if (!outlet.has_pending()) {
            break;
        }
        steady_now += std::chrono::milliseconds{2};
        ASSERT_TRUE(outlet.service_pending());
    }
    drain_available_aus(pair.value().consumer, received);

    EXPECT_FALSE(outlet.has_pending());
    EXPECT_EQ(outlet.pending_units(), 0U);
    EXPECT_EQ(outlet.pending_bytes(), 0U);
    EXPECT_EQ(idr_requests, 0U);
    EXPECT_EQ(std::count_if(logs.begin(), logs.end(), [](const std::string& s) {
        return s.find("\"event\":\"video_dropped\"") != std::string::npos;
    }), 0);
    EXPECT_NE(std::find_if(logs.begin(), logs.end(), [](const std::string& s) {
        return s.find("\"event\":\"video_backpressure_held\"") != std::string::npos;
    }), logs.end());
    EXPECT_NE(std::find_if(logs.begin(), logs.end(), [](const std::string& s) {
        return s.find("\"event\":\"video_backpressure_released\"") != std::string::npos;
    }), logs.end());

    ASSERT_EQ(received.size(), expected.size());
    for (std::size_t i = 0; i < expected.size(); ++i) {
        EXPECT_EQ(received[i].frame, expected[i].frame) << "frame mismatch at index " << i;
        EXPECT_EQ(received[i].idr, expected[i].idr) << "idr mismatch at index " << i;
        EXPECT_EQ(received[i].payload, expected[i].payload) << "payload mismatch at index " << i;
    }
    EXPECT_FALSE(pair.value().consumer.waiting_idr());
    EXPECT_EQ(pair.value().consumer.rejected(), 0U);
    EXPECT_EQ(pair.value().consumer.suppressed(), 0U);
    EXPECT_EQ(pair.value().consumer.resyncs(), 1U);
}

TEST(WiredReceiver, VideoOutletSustainedBackpressureOverflowEntersWaitingIdrAndRequestsIdr) {
    auto steady_now = std::chrono::steady_clock::time_point{std::chrono::seconds{200}};
    std::size_t idr_requests = 0;
    std::vector<std::string> logs;
    VideoOutlet outlet{[&](const std::string& line) { logs.push_back(line); }};
    outlet.set_idr_recovery({
        [] { return true; },
        [&idr_requests]() -> aa::core::Result<void> { ++idr_requests; return {}; },
        [&steady_now] { return steady_now; },
    });

    auto pair = videotest::make_pair({});
    ASSERT_TRUE(pair);

    bool force_would_block = false;
    pair.value().producer.set_datagram_send_for_test(
        [&force_would_block](int fd, const void* buf, std::size_t len, int flags,
                             int& out_errno) -> std::ptrdiff_t {
            if (force_would_block) {
                out_errno = EAGAIN;
                return -1;
            }
            const auto sent = ::send(fd, buf, len, flags);
            out_errno = (sent < 0) ? errno : 0;
            return sent;
        });
    outlet.install(std::move(pair.value().producer));

    const auto profile = p::VideoProfile{1920, 1080, 60, p::VideoCodec::h265};
    const auto budget = aa::ipc::recommended_backpressure_budget(profile); // 1 MiB, 50 ms
    const auto idr = make_h265_au(true, 16 * 1024, std::byte{0x10});
    p::MessageHeader hdr{p::ChannelRole::video, 1, {100}};
    hdr.video_profile = profile;
    hdr.video_session = 1;
    hdr.video_generation = 1;
    ASSERT_TRUE(outlet.on_message({hdr, idr}));
    ASSERT_TRUE(receive_complete_au(pair.value().consumer).has_value());

    // Stall socket indefinitely and push 100 KB P-frames until byte budget overflows.
    force_would_block = true;
    const auto chunk = make_h265_au(false, 100 * 1024, std::byte{0x22});
    const std::size_t max_chunks = budget.max_bytes / chunk.size();
    ASSERT_GT(max_chunks, 0U);
    std::uint64_t seq = 2;
    for (std::size_t i = 0; i < max_chunks; ++i) {
        hdr.sequence = seq++;
        hdr.timestamp = aa::core::Nanoseconds{static_cast<std::int64_t>(seq) * 16'000'000};
        ASSERT_TRUE(outlet.on_message({hdr, chunk}));
        EXPECT_LE(outlet.pending_bytes(), budget.max_bytes);
        EXPECT_EQ(idr_requests, 0U);
    }
    EXPECT_EQ(outlet.pending_units(), max_chunks);
    EXPECT_EQ(outlet.pending_bytes(), max_chunks * chunk.size());

    // Next 100 KB P-frame exceeds budget.max_bytes -> drop, backpressure IDR request, waiting_idr.
    hdr.sequence = seq++;
    hdr.timestamp = aa::core::Nanoseconds{static_cast<std::int64_t>(seq) * 16'000'000};
    ASSERT_TRUE(outlet.on_message({hdr, chunk}));
    EXPECT_FALSE(outlet.has_pending());
    EXPECT_EQ(idr_requests, 1U);
    EXPECT_NE(std::find_if(logs.begin(), logs.end(), [](const std::string& s) {
        return s.find("\"event\":\"video_dropped\",\"reason\":\"backpressure\"") != std::string::npos;
    }), logs.end());
    EXPECT_NE(std::find(logs.begin(), logs.end(),
                        "{\"event\":\"idr_requested\",\"source\":\"producer\",\"reason\":\"backpressure\"}"),
              logs.end());

    // Next P-frame while socket is now writable is suppressed as waiting_idr until fresh IDR arrives.
    force_would_block = false;
    hdr.sequence = seq++;
    ASSERT_TRUE(outlet.on_message({hdr, make_h265_au(false, 1024, std::byte{0x33})}));
    const auto none = pair.value().consumer.receive(Milliseconds{0});
    EXPECT_FALSE(none);

    steady_now += std::chrono::milliseconds{80};
    hdr.sequence = seq++;
    ASSERT_TRUE(outlet.on_message({hdr, idr}));
    const auto recovered = receive_complete_au(pair.value().consumer);
    ASSERT_TRUE(recovered.has_value());
    EXPECT_TRUE(recovered->idr);
}

TEST(WiredReceiver, VideoOutletResetAndConsumerReplacementClearHeldAccessUnits) {
    auto steady_now = std::chrono::steady_clock::time_point{std::chrono::seconds{300}};
    std::vector<std::string> logs;
    VideoOutlet outlet{[&](const std::string& line) { logs.push_back(line); }};
    outlet.set_idr_recovery({[] { return true; }, {}, [&steady_now] { return steady_now; }});

    auto pair1 = videotest::make_pair({});
    ASSERT_TRUE(pair1);
    bool force_would_block = false;
    pair1.value().producer.set_datagram_send_for_test(
        [&force_would_block](int fd, const void* buf, std::size_t len, int flags,
                             int& out_errno) -> std::ptrdiff_t {
            if (force_would_block) {
                out_errno = EAGAIN;
                return -1;
            }
            const auto sent = ::send(fd, buf, len, flags);
            out_errno = (sent < 0) ? errno : 0;
            return sent;
        });
    outlet.install(std::move(pair1.value().producer));

    const auto profile = p::VideoProfile{2560, 1440, 60, p::VideoCodec::h265};
    p::MessageHeader hdr{p::ChannelRole::video, 1, {100}};
    hdr.video_profile = profile;
    hdr.video_session = 1;
    hdr.video_generation = 1;
    ASSERT_TRUE(outlet.on_message({hdr, make_h265_au(true, 1024, std::byte{0x10})}));
    ASSERT_TRUE(receive_complete_au(pair1.value().consumer).has_value());

    // 1) Reset clears held AUs and must not deliver old held frames when stream resumes.
    force_would_block = true;
    hdr.sequence = 2;
    ASSERT_TRUE(outlet.on_message({hdr, make_h265_au(false, 2048, std::byte{0xaa})}));
    hdr.sequence = 3;
    ASSERT_TRUE(outlet.on_message({hdr, make_h265_au(false, 2048, std::byte{0xbb})}));
    EXPECT_EQ(outlet.pending_units(), 2U);
    EXPECT_EQ(outlet.pending_bytes(), 4096U);

    outlet.reset();
    EXPECT_FALSE(outlet.has_pending());
    EXPECT_EQ(outlet.pending_units(), 0U);
    EXPECT_EQ(outlet.pending_bytes(), 0U);
    EXPECT_EQ(std::count_if(logs.begin(), logs.end(), [](const std::string& s) {
        return s.find("\"event\":\"video_backpressure_released\"") != std::string::npos;
    }), 0);

    force_would_block = false;
    const auto fresh_idr_after_reset = make_h265_au(true, 1024, std::byte{0x55});
    hdr.sequence = 4;
    hdr.video_session = 2;
    ASSERT_TRUE(outlet.on_message({hdr, fresh_idr_after_reset}));
    const auto after_reset = receive_complete_au(pair1.value().consumer);
    ASSERT_TRUE(after_reset.has_value());
    EXPECT_EQ(after_reset->payload, to_u8(fresh_idr_after_reset));

    // 2) Consumer replacement clears held AUs queued for the prior consumer.
    force_would_block = true;
    hdr.sequence = 5;
    ASSERT_TRUE(outlet.on_message({hdr, make_h265_au(false, 2048, std::byte{0xcc})}));
    EXPECT_EQ(outlet.pending_units(), 1U);

    auto pair2 = videotest::make_pair({});
    ASSERT_TRUE(pair2);
    outlet.install(std::move(pair2.value().producer));
    EXPECT_FALSE(outlet.has_pending());
    EXPECT_EQ(outlet.pending_units(), 0U);
    EXPECT_EQ(outlet.pending_bytes(), 0U);

    const auto replacement_idr = make_h265_au(true, 1024, std::byte{0x77});
    hdr.sequence = 6;
    ASSERT_TRUE(outlet.on_message({hdr, replacement_idr}));
    const auto got2 = receive_complete_au(pair2.value().consumer);
    ASSERT_TRUE(got2.has_value());
    EXPECT_EQ(got2->payload, to_u8(replacement_idr));
}

TEST(WiredReceiver, VideoOutletBackpressureAgeBoundUsesInjectedClock) {
    auto steady_now = std::chrono::steady_clock::time_point{std::chrono::seconds{400}};
    std::size_t idr_requests = 0;
    std::vector<std::string> logs;
    VideoOutlet outlet{[&](const std::string& line) { logs.push_back(line); }};
    outlet.set_idr_recovery({
        [] { return true; },
        [&idr_requests]() -> aa::core::Result<void> { ++idr_requests; return {}; },
        [&steady_now] { return steady_now; },
    });

    auto pair = videotest::make_pair({});
    ASSERT_TRUE(pair);
    bool force_would_block = false;
    pair.value().producer.set_datagram_send_for_test(
        [&force_would_block](int fd, const void* buf, std::size_t len, int flags,
                             int& out_errno) -> std::ptrdiff_t {
            if (force_would_block) {
                out_errno = EAGAIN;
                return -1;
            }
            const auto sent = ::send(fd, buf, len, flags);
            out_errno = (sent < 0) ? errno : 0;
            return sent;
        });
    outlet.install(std::move(pair.value().producer));

    const auto profile = p::VideoProfile{2560, 1440, 60, p::VideoCodec::h265};
    const auto budget = aa::ipc::recommended_backpressure_budget(profile);
    ASSERT_EQ(budget.max_age, std::chrono::milliseconds{50});

    p::MessageHeader hdr{p::ChannelRole::video, 1, {100}};
    hdr.video_profile = profile;
    hdr.video_session = 1;
    hdr.video_generation = 1;
    ASSERT_TRUE(outlet.on_message({hdr, make_h265_au(true, 1024, std::byte{0x10})}));
    ASSERT_TRUE(receive_complete_au(pair.value().consumer).has_value());

    // Hold a single small P-frame well below max_bytes.
    force_would_block = true;
    hdr.sequence = 2;
    ASSERT_TRUE(outlet.on_message({hdr, make_h265_au(false, 4096, std::byte{0x20})}));
    ASSERT_EQ(outlet.pending_units(), 1U);
    EXPECT_EQ(idr_requests, 0U);

    // At max_age - 1 ms according to injected clock: must still be held.
    steady_now += budget.max_age - std::chrono::milliseconds{1};
    ASSERT_TRUE(outlet.service_pending());
    EXPECT_TRUE(outlet.has_pending());
    EXPECT_EQ(outlet.pending_units(), 1U);
    EXPECT_EQ(idr_requests, 0U);
    EXPECT_EQ(std::count_if(logs.begin(), logs.end(), [](const std::string& s) {
        return s.find("\"event\":\"video_dropped\"") != std::string::npos;
    }), 0);

    // Reaching max_age (+1 ms) expires the hold and triggers drop + IDR request.
    steady_now += std::chrono::milliseconds{1};
    ASSERT_TRUE(outlet.service_pending());
    EXPECT_FALSE(outlet.has_pending());
    EXPECT_EQ(outlet.pending_units(), 0U);
    EXPECT_EQ(outlet.pending_bytes(), 0U);
    EXPECT_EQ(idr_requests, 1U);
    EXPECT_NE(std::find_if(logs.begin(), logs.end(), [](const std::string& s) {
        return s.find("\"event\":\"video_dropped\",\"reason\":\"backpressure\"") != std::string::npos;
    }), logs.end());
}

TEST(WiredReceiver, VideoOutletResetAfterHeldAccessUnitRestoresWaitingIdr) {
    auto steady_now = std::chrono::steady_clock::time_point{std::chrono::seconds{500}};
    std::size_t idr_requests = 0;
    std::vector<std::string> logs;
    VideoOutlet outlet{[&](const std::string& line) { logs.push_back(line); }};
    outlet.set_idr_recovery({
        [] { return true; },
        [&idr_requests]() -> aa::core::Result<void> { ++idr_requests; return {}; },
        [&steady_now] { return steady_now; },
    });

    auto pair = videotest::make_pair({});
    ASSERT_TRUE(pair);

    std::size_t fail_from_datagram = 0; // 0 = allow all, 1 = fail datagram 0, 2 = fail datagram 2+
    std::size_t au_datagram_index = 0;
    pair.value().producer.set_datagram_send_for_test(
        [&](int fd, const void* buf, std::size_t len, int flags,
            int& out_errno) -> std::ptrdiff_t {
            ++au_datagram_index;
            if (fail_from_datagram != 0 && au_datagram_index >= fail_from_datagram) {
                out_errno = EAGAIN;
                return -1;
            }
            const auto sent = ::send(fd, buf, len, flags);
            out_errno = (sent < 0) ? errno : 0;
            return sent;
        });
    outlet.install(std::move(pair.value().producer));

    const auto profile = p::VideoProfile{2560, 1440, 60, p::VideoCodec::h265};
    p::MessageHeader hdr{p::ChannelRole::video, 1, {100}};
    hdr.video_profile = profile;
    hdr.video_session = 1;
    hdr.video_generation = 1;

    const auto initial_idr = make_unique_h265_au(true, 4 * 1024, 0x11U);
    ASSERT_TRUE(outlet.on_message({hdr, initial_idr}));
    const auto got_init = receive_complete_au(pair.value().consumer);
    ASSERT_TRUE(got_init.has_value());
    EXPECT_EQ(got_init->frame, 1U);

    // Phase A: EAGAIN on fragment 0 (partial.active == false) holds a P-frame, then reset().
    fail_from_datagram = 1;
    au_datagram_index = 0;
    hdr.sequence = 2;
    hdr.timestamp = aa::core::Nanoseconds{16'666'667};
    ASSERT_TRUE(outlet.on_message({hdr, make_unique_h265_au(false, 4 * 1024, 0x22U)}));
    EXPECT_TRUE(outlet.has_pending());
    EXPECT_EQ(outlet.pending_units(), 1U);

    outlet.reset();
    EXPECT_FALSE(outlet.has_pending());
    EXPECT_EQ(outlet.pending_units(), 0U);
    EXPECT_EQ(outlet.pending_bytes(), 0U);
    EXPECT_NE(std::find_if(logs.begin(), logs.end(), [](const std::string& s) {
        return s.find("\"event\":\"video_dropped\",\"reason\":\"reset\"") != std::string::npos;
    }), logs.end());
    EXPECT_EQ(std::count_if(logs.begin(), logs.end(), [](const std::string& s) {
        return s.find("\"event\":\"video_backpressure_released\"") != std::string::npos;
    }), 0);

    // Unblock socket and send a non-IDR first in the resumed session: must be suppressed + request IDR.
    fail_from_datagram = 0;
    std::vector<aa::ipc::VideoAccessUnit> suppressed_drain;
    hdr.video_profile = profile;
    hdr.video_session = 2;
    hdr.video_generation = 1;
    hdr.sequence = 3;
    hdr.timestamp = aa::core::Nanoseconds{33'333'334};
    ASSERT_TRUE(outlet.on_message({hdr, make_unique_h265_au(false, 4 * 1024, 0x33U)}));
    drain_available_aus(pair.value().consumer, suppressed_drain);
    EXPECT_TRUE(suppressed_drain.empty());
    EXPECT_EQ(idr_requests, 1U);
    EXPECT_NE(std::find(logs.begin(), logs.end(),
                        "{\"event\":\"idr_requested\",\"source\":\"producer\",\"reason\":\"waiting_idr\"}"),
              logs.end());

    // Subsequent fresh IDR delivers and clears waiting_idr.
    const auto fresh_idr_a = make_unique_h265_au(true, 8 * 1024, 0x44U);
    hdr.sequence = 4;
    hdr.timestamp = aa::core::Nanoseconds{50'000'001};
    ASSERT_TRUE(outlet.on_message({hdr, fresh_idr_a}));
    const auto got_a = receive_complete_au(pair.value().consumer);
    ASSERT_TRUE(got_a.has_value());
    EXPECT_TRUE(got_a->idr);
    EXPECT_EQ(got_a->payload, to_u8(fresh_idr_a));

    // Phase B: EAGAIN mid-AU (partial.active == true after datagram 1 was sent) -> reset().
    steady_now += std::chrono::seconds{5};
    fail_from_datagram = 2;
    au_datagram_index = 0;
    hdr.sequence = 5;
    hdr.timestamp = aa::core::Nanoseconds{66'666'668};
    ASSERT_TRUE(outlet.on_message({hdr, make_unique_h265_au(false, 100 * 1024, 0x55U)}));
    EXPECT_TRUE(outlet.has_pending());
    EXPECT_EQ(outlet.pending_units(), 1U);

    outlet.reset();
    EXPECT_FALSE(outlet.has_pending());
    EXPECT_EQ(outlet.pending_units(), 0U);
    EXPECT_EQ(outlet.pending_bytes(), 0U);
    EXPECT_EQ(std::count_if(logs.begin(), logs.end(), [](const std::string& s) {
        return s.find("\"event\":\"video_backpressure_released\"") != std::string::npos;
    }), 0);

    // Non-IDR in new session is still suppressed, partial fragment is ignored on recovery, and IDR wins.
    fail_from_datagram = 0;
    suppressed_drain.clear();
    drain_available_aus(pair.value().consumer, suppressed_drain);
    EXPECT_TRUE(suppressed_drain.empty());

    hdr.video_profile = profile;
    hdr.video_session = 3;
    hdr.sequence = 6;
    hdr.timestamp = aa::core::Nanoseconds{83'333'335};
    ASSERT_TRUE(outlet.on_message({hdr, make_unique_h265_au(false, 4 * 1024, 0x66U)}));
    drain_available_aus(pair.value().consumer, suppressed_drain);
    EXPECT_TRUE(suppressed_drain.empty());
    EXPECT_EQ(idr_requests, 2U);

    const auto fresh_idr_b = make_unique_h265_au(true, 8 * 1024, 0x77U);
    hdr.sequence = 7;
    hdr.timestamp = aa::core::Nanoseconds{100'000'002};
    ASSERT_TRUE(outlet.on_message({hdr, fresh_idr_b}));
    const auto got_b = receive_complete_au(pair.value().consumer);
    ASSERT_TRUE(got_b.has_value());
    EXPECT_TRUE(got_b->idr);
    EXPECT_EQ(got_b->payload, to_u8(fresh_idr_b));
    EXPECT_FALSE(pair.value().consumer.waiting_idr());

    outlet.close();
    EXPECT_EQ(std::count_if(logs.begin(), logs.end(), [](const std::string& s) {
        return s.find("\"event\":\"video_backpressure_released\"") != std::string::npos;
    }), 0);
    EXPECT_NE(std::find_if(logs.begin(), logs.end(), [](const std::string& s) {
        return s.find("\"event\":\"decode_stats\",\"frame_drops\":4") != std::string::npos;
    }), logs.end());
}

TEST(WiredReceiver, VideoOutletEpochChangeWhileHeldRestoresWaitingIdrAndDropsStaleFrames) {
    auto steady_now = std::chrono::steady_clock::time_point{std::chrono::seconds{600}};
    std::size_t idr_requests = 0;
    std::vector<std::string> logs;
    VideoOutlet outlet{[&](const std::string& line) { logs.push_back(line); }};
    outlet.set_idr_recovery({
        [] { return true; },
        [&idr_requests]() -> aa::core::Result<void> { ++idr_requests; return {}; },
        [&steady_now] { return steady_now; },
    });

    auto pair = videotest::make_pair({});
    ASSERT_TRUE(pair);

    std::size_t fail_from_datagram = 0;
    std::size_t au_datagram_index = 0;
    pair.value().producer.set_datagram_send_for_test(
        [&](int fd, const void* buf, std::size_t len, int flags,
            int& out_errno) -> std::ptrdiff_t {
            ++au_datagram_index;
            if (fail_from_datagram != 0 && au_datagram_index >= fail_from_datagram) {
                out_errno = EAGAIN;
                return -1;
            }
            const auto sent = ::send(fd, buf, len, flags);
            out_errno = (sent < 0) ? errno : 0;
            return sent;
        });
    outlet.install(std::move(pair.value().producer));

    const auto profile = p::VideoProfile{2560, 1440, 60, p::VideoCodec::h265};
    p::MessageHeader hdr{p::ChannelRole::video, 1, {100}};
    hdr.video_profile = profile;
    hdr.video_session = 1;
    hdr.video_generation = 1;

    ASSERT_TRUE(outlet.on_message({hdr, make_unique_h265_au(true, 4 * 1024, 0x11U)}));
    ASSERT_TRUE(receive_complete_au(pair.value().consumer).has_value());

    // Phase A: EAGAIN on fragment 0 (partial.active == false) holds stale frame from session 1.
    fail_from_datagram = 1;
    au_datagram_index = 0;
    hdr.sequence = 2;
    hdr.timestamp = aa::core::Nanoseconds{16'666'667};
    ASSERT_TRUE(outlet.on_message({hdr, make_unique_h265_au(false, 4 * 1024, 0x22U)}));
    EXPECT_TRUE(outlet.has_pending());
    EXPECT_EQ(outlet.pending_units(), 1U);

    // Socket recovers simultaneously with an epoch change carrying a non-IDR frame:
    // held frame must be dropped ("stream_reset") and new non-IDR suppressed + IDR requested.
    fail_from_datagram = 0;
    std::vector<aa::ipc::VideoAccessUnit> suppressed_drain;
    hdr.video_session = 2;
    hdr.sequence = 3;
    hdr.timestamp = aa::core::Nanoseconds{33'333'334};
    ASSERT_TRUE(outlet.on_message({hdr, make_unique_h265_au(false, 4 * 1024, 0x33U)}));
    EXPECT_FALSE(outlet.has_pending());
    EXPECT_EQ(outlet.pending_units(), 0U);
    drain_available_aus(pair.value().consumer, suppressed_drain);
    EXPECT_TRUE(suppressed_drain.empty());
    EXPECT_EQ(idr_requests, 1U);
    EXPECT_NE(std::find_if(logs.begin(), logs.end(), [](const std::string& s) {
        return s.find("\"event\":\"video_dropped\",\"reason\":\"stream_reset\"") != std::string::npos;
    }), logs.end());
    EXPECT_NE(std::find(logs.begin(), logs.end(),
                        "{\"event\":\"idr_requested\",\"source\":\"producer\",\"reason\":\"waiting_idr\"}"),
              logs.end());
    EXPECT_EQ(std::count_if(logs.begin(), logs.end(), [](const std::string& s) {
        return s.find("\"event\":\"video_backpressure_released\"") != std::string::npos;
    }), 0);

    // Fresh IDR in session 2 succeeds.
    const auto fresh_idr_a = make_unique_h265_au(true, 8 * 1024, 0x44U);
    hdr.sequence = 4;
    hdr.timestamp = aa::core::Nanoseconds{50'000'001};
    ASSERT_TRUE(outlet.on_message({hdr, fresh_idr_a}));
    const auto got_a = receive_complete_au(pair.value().consumer);
    ASSERT_TRUE(got_a.has_value());
    EXPECT_TRUE(got_a->idr);
    EXPECT_EQ(got_a->payload, to_u8(fresh_idr_a));

    // Phase B: EAGAIN mid-AU (partial.active == true) holds stale frame in session 2, then epoch 3 non-IDR.
    steady_now += std::chrono::seconds{5};
    fail_from_datagram = 2;
    au_datagram_index = 0;
    hdr.sequence = 5;
    hdr.timestamp = aa::core::Nanoseconds{66'666'668};
    ASSERT_TRUE(outlet.on_message({hdr, make_unique_h265_au(false, 100 * 1024, 0x55U)}));
    EXPECT_TRUE(outlet.has_pending());
    EXPECT_EQ(outlet.pending_units(), 1U);

    fail_from_datagram = 0;
    suppressed_drain.clear();
    hdr.video_session = 3;
    hdr.sequence = 6;
    hdr.timestamp = aa::core::Nanoseconds{83'333'335};
    ASSERT_TRUE(outlet.on_message({hdr, make_unique_h265_au(false, 4 * 1024, 0x66U)}));
    EXPECT_FALSE(outlet.has_pending());
    drain_available_aus(pair.value().consumer, suppressed_drain);
    EXPECT_TRUE(suppressed_drain.empty());
    EXPECT_EQ(idr_requests, 2U);

    // Fresh IDR in session 3 recovers cleanly.
    const auto fresh_idr_b = make_unique_h265_au(true, 8 * 1024, 0x77U);
    hdr.sequence = 7;
    hdr.timestamp = aa::core::Nanoseconds{100'000'002};
    ASSERT_TRUE(outlet.on_message({hdr, fresh_idr_b}));
    const auto got_b = receive_complete_au(pair.value().consumer);
    ASSERT_TRUE(got_b.has_value());
    EXPECT_TRUE(got_b->idr);
    EXPECT_EQ(got_b->payload, to_u8(fresh_idr_b));
    EXPECT_FALSE(pair.value().consumer.waiting_idr());

    outlet.close();
    EXPECT_EQ(std::count_if(logs.begin(), logs.end(), [](const std::string& s) {
        return s.find("\"event\":\"video_backpressure_released\"") != std::string::npos;
    }), 0);
    EXPECT_NE(std::find_if(logs.begin(), logs.end(), [](const std::string& s) {
        return s.find("\"event\":\"decode_stats\",\"frame_drops\":4") != std::string::npos;
    }), logs.end());
}

namespace {

// Wireless playout (credit window + playout, 2026-11-20): video is held for the audio playout depth and then
// forwarded with its arrival stamp, so the display's paint latency includes the
// same offset as audio_write_completed's presented latency.
TEST(WiredReceiver, PresentationDelayHoldsVideoForThePlayoutDepthWithItsArrivalStamp) {
    using namespace std::chrono_literals;
    std::vector<std::string> logs;
    VideoOutlet outlet{[&](const std::string& line) { logs.push_back(line); }};
    auto now = std::chrono::steady_clock::time_point{} + 10s;
    VideoOutlet::IdrRecoveryHooks hooks;
    hooks.clock = [&] { return now; };
    outlet.set_idr_recovery(std::move(hooks));
    auto pair = videotest::make_pair({});
    ASSERT_TRUE(pair);
    outlet.install(std::move(pair.value().producer));
    outlet.set_presentation_delay(120ms);
    const auto complete = [&](Milliseconds wait) {
        const auto received = pair.value().consumer.receive(wait);
        return received && received.value() == aa::ipc::ReceiveStatus::complete;
    };
    const p::MessageHeader header{p::ChannelRole::video, 1, aa::core::Nanoseconds{5'000'000'000}};
    ASSERT_TRUE(outlet.on_message({header, wiredtest::kVideoIdr}));
    EXPECT_TRUE(outlet.has_pending());
    EXPECT_EQ(outlet.delayed_units(), 1U);
    EXPECT_FALSE(complete(Milliseconds{20}));
    now += 119ms;
    ASSERT_TRUE(outlet.service_pending());
    EXPECT_FALSE(complete(Milliseconds{20}));
    now += 1ms;
    ASSERT_TRUE(outlet.service_pending());
    ASSERT_TRUE(complete(Milliseconds{500}));
    EXPECT_EQ(pair.value().consumer.access_unit().timestamp_ns, 5'000'000'000ULL);
    EXPECT_TRUE(pair.value().consumer.access_unit().idr);
    EXPECT_FALSE(outlet.has_pending());

    // Order is kept: a later frame never overtakes a held one.
    const p::MessageHeader second{p::ChannelRole::video, 2, aa::core::Nanoseconds{5'100'000'000}};
    const p::MessageHeader third{p::ChannelRole::video, 3, aa::core::Nanoseconds{5'110'000'000}};
    ASSERT_TRUE(outlet.on_message({second, wiredtest::kVideoIdr}));
    now += 10ms;
    ASSERT_TRUE(outlet.on_message({third, wiredtest::kVideoIdr}));
    EXPECT_EQ(outlet.delayed_units(), 2U);
    now += 110ms; // only the second frame is due
    ASSERT_TRUE(outlet.service_pending());
    ASSERT_TRUE(complete(Milliseconds{500}));
    EXPECT_EQ(pair.value().consumer.access_unit().timestamp_ns, 5'100'000'000ULL);
    EXPECT_EQ(outlet.delayed_units(), 1U);
    // A stream reset drops what is still held instead of sending it late.
    outlet.reset();
    EXPECT_FALSE(outlet.has_pending());
    now += 1s;
    ASSERT_TRUE(outlet.service_pending());
    EXPECT_FALSE(complete(Milliseconds{20}));
}

// #85 PR 7 (§12): with the opt-in pacing log, every held frame's slot goes to
// that file with the AU id the consumer receives; no receiver log changes.
// Off (the default), nothing is recorded and the logs are the same.
TEST(WiredReceiver, PacingLogRecordsHeldFramesWithTheirAuIdAndNothingElseChanges) {
    using namespace std::chrono_literals;
    const auto run = [](std::shared_ptr<aa::wired_receiver::ReleaseLog> pacing) {
        std::vector<std::string> lines;
        std::uint64_t frame = 0;
        {
            VideoOutlet outlet{[&](const std::string& line) { lines.push_back("log " + line); },
                               [&](std::string_view kind, const std::string& line) {
                                   lines.push_back("media " + std::string{kind} + " " + line);
                               }};
            auto now = std::chrono::steady_clock::time_point{} + 10s;
            VideoOutlet::IdrRecoveryHooks hooks;
            hooks.clock = [&] { return now; };
            outlet.set_idr_recovery(std::move(hooks));
            if (pacing) { outlet.set_release_log(pacing); }
            auto pair = videotest::make_pair({});
            EXPECT_TRUE(pair);
            outlet.install(std::move(pair.value().producer));
            outlet.set_presentation_delay(120ms);
            EXPECT_TRUE(outlet.on_message({p::MessageHeader{p::ChannelRole::video, 1,
                                                            aa::core::Nanoseconds{5'000'000'000}},
                                           wiredtest::kVideoIdr}));
            now += 125ms; // released 5 ms after its slot
            EXPECT_TRUE(outlet.service_pending());
            const auto received = pair.value().consumer.receive(Milliseconds{500});
            EXPECT_TRUE(received && received.value() == aa::ipc::ReceiveStatus::complete);
            frame = pair.value().consumer.access_unit().frame;
            outlet.close();
        }
        return std::make_pair(lines, frame);
    };
    const auto off = run(nullptr);
    const auto path = testing::TempDir() + "receiver_pacing.jsonl";
    std::shared_ptr<aa::wired_receiver::ReleaseLog> log =
        aa::wired_receiver::ReleaseLog::open(path, aa::wired_receiver::release_record_json);
    ASSERT_TRUE(log);
    const auto on = run(log);
    log.reset(); // drains and ends the file
    // The receiver's own logs are the same either way, but for times.
    const auto strip = [](std::vector<std::string> lines) {
        for (auto& line : lines) { line = std::regex_replace(line, std::regex{"[0-9]{6,}"}, "N"); }
        return lines;
    };
    EXPECT_EQ(strip(on.first), strip(off.first));
    for (const auto& line : on.first) { EXPECT_EQ(line.find("video_release"), std::string::npos) << line; }
    std::ifstream in(path);
    const std::string text{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    EXPECT_TRUE(std::regex_match(text, std::regex{
        "\\{\"event\":\"video_release\",\"frame\":" + std::to_string(on.second) +
        ",\"timestamp_ns\":5000000000,\"stream_epoch\":[0-9]+,\"slot_ns\":10120000000,"
        "\"arrived_ns\":10000000000,\"released_ns\":10125000000\\}\n"
        "\\{\"event\":\"pacing_log_end\",\"dropped\":0,\"io_errors\":0\\}\n"})) << text;
    EXPECT_GT(on.second, 0U);
}

// Without a delay (wired) a frame is forwarded during on_message as before.
TEST(WiredReceiver, NoPresentationDelayForwardsAtOnce) {
    VideoOutlet outlet{[](const std::string&) {}};
    auto pair = videotest::make_pair({});
    ASSERT_TRUE(pair);
    outlet.install(std::move(pair.value().producer));
    const p::MessageHeader header{p::ChannelRole::video, 1, aa::core::Nanoseconds{7}};
    ASSERT_TRUE(outlet.on_message({header, wiredtest::kVideoIdr}));
    EXPECT_FALSE(outlet.has_pending());
    const auto received = pair.value().consumer.receive(Milliseconds{500});
    ASSERT_TRUE(received);
    EXPECT_EQ(received.value(), aa::ipc::ReceiveStatus::complete);
    EXPECT_EQ(pair.value().consumer.access_unit().timestamp_ns, 7U);
}

} // namespace

namespace {

// Neon P3: frames still held for the playout delay are older than a
// backpressure overflow's recovery IDR. They are dropped with the overflowed
// queue instead of dripping out after it.
TEST(WiredReceiver, PresentationDelayDropsHeldFramesOnBackpressureOverflow) {
    using namespace std::chrono_literals;
    auto now = std::chrono::steady_clock::time_point{} + 200s;
    std::size_t idr_requests = 0;
    std::vector<std::string> logs;
    VideoOutlet outlet{[&](const std::string& line) { logs.push_back(line); }};
    outlet.set_idr_recovery({
        [] { return true; },
        [&idr_requests]() -> aa::core::Result<void> { ++idr_requests; return {}; },
        [&now] { return now; },
    });
    auto pair = videotest::make_pair({});
    ASSERT_TRUE(pair);
    bool force_would_block = false;
    pair.value().producer.set_datagram_send_for_test(
        [&force_would_block](int fd, const void* buf, std::size_t len, int flags,
                             int& out_errno) -> std::ptrdiff_t {
            if (force_would_block) { out_errno = EAGAIN; return -1; }
            const auto sent = ::send(fd, buf, len, flags);
            out_errno = (sent < 0) ? errno : 0;
            return sent;
        });
    outlet.install(std::move(pair.value().producer));
    outlet.set_presentation_delay(120ms);
    const auto profile = p::VideoProfile{1920, 1080, 60, p::VideoCodec::h265};
    p::MessageHeader hdr{p::ChannelRole::video, 1, {100}};
    hdr.video_profile = profile;
    hdr.video_session = 1;
    hdr.video_generation = 1;
    ASSERT_TRUE(outlet.on_message({hdr, make_h265_au(true, 16 * 1024, std::byte{0x10})}));
    now += 120ms;
    ASSERT_TRUE(outlet.service_pending());
    ASSERT_TRUE(receive_complete_au(pair.value().consumer).has_value());

    // The socket stalls. Enough 100 KB P-frames to overflow the active profile's
    // byte budget arrive together, then three more 100 ms later; when the first
    // burst comes due it overflows the byte budget and drops the held frames too.
    force_would_block = true;
    const auto chunk = make_h265_au(false, 100 * 1024, std::byte{0x22});
    const auto budget = aa::ipc::recommended_backpressure_budget(profile);
    const std::size_t overflow_burst = budget.max_bytes / chunk.size() + 1U;
    for (std::size_t i = 0; i < overflow_burst; ++i) {
        ++hdr.sequence;
        ASSERT_TRUE(outlet.on_message({hdr, chunk}));
    }
    now += 100ms;
    for (int i = 0; i < 3; ++i) {
        ++hdr.sequence;
        ASSERT_TRUE(outlet.on_message({hdr, chunk}));
    }
    EXPECT_EQ(outlet.delayed_units(), overflow_burst + 3U);
    now += 20ms;
    ASSERT_TRUE(outlet.service_pending());
    EXPECT_EQ(idr_requests, 1U);
    EXPECT_EQ(outlet.delayed_units(), 0U);
    EXPECT_FALSE(outlet.has_pending());
}

// Neon P3: a consumer that disconnects takes the held frames with it.
TEST(WiredReceiver, PresentationDelayDropsHeldFramesWhenTheConsumerDisconnects) {
    using namespace std::chrono_literals;
    auto now = std::chrono::steady_clock::time_point{} + 300s;
    VideoOutlet outlet{[](const std::string&) {}};
    VideoOutlet::IdrRecoveryHooks hooks;
    hooks.clock = [&] { return now; };
    outlet.set_idr_recovery(std::move(hooks));
    auto pair = videotest::make_pair({});
    ASSERT_TRUE(pair);
    outlet.install(std::move(pair.value().producer));
    outlet.set_presentation_delay(120ms);
    const p::MessageHeader first{p::ChannelRole::video, 1, aa::core::Nanoseconds{1}};
    const p::MessageHeader second{p::ChannelRole::video, 2, aa::core::Nanoseconds{2}};
    ASSERT_TRUE(outlet.on_message({first, wiredtest::kVideoIdr}));
    now += 50ms;
    ASSERT_TRUE(outlet.on_message({second, wiredtest::kVideoIdr}));
    pair.value().consumer.close();
    now += 70ms; // only the first frame is due: its send finds the peer gone
    ASSERT_TRUE(outlet.service_pending());
    EXPECT_EQ(outlet.delayed_units(), 0U);
    EXPECT_FALSE(outlet.has_pending());
}

} // namespace

namespace {

// N1: on the wireless receiver the video hold follows the audio playout offset
// reported for the frame's own timestamp, read per frame. A shorter hold
// never lets a later frame overtake a held one, and the applied hold falls by
// at most half the time that passes, so no frame is pinned behind another's
// due; a longer one holds the next frames longer at once.
TEST(WiredReceiver, PresentationDelaySourceIsReadPerFrameAndKeepsOrder) {
    using namespace std::chrono_literals;
    auto now = std::chrono::steady_clock::time_point{} + 400s;
    VideoOutlet outlet{[](const std::string&) {}};
    VideoOutlet::IdrRecoveryHooks hooks;
    hooks.clock = [&] { return now; };
    outlet.set_idr_recovery(std::move(hooks));
    auto pair = videotest::make_pair({});
    ASSERT_TRUE(pair);
    outlet.install(std::move(pair.value().producer));
    // The hold is the offset of the audio each frame's content pairs with:
    // frame n is keyed by its timestamp n.
    std::map<std::int64_t, std::chrono::nanoseconds> hold{{1, 120ms}, {2, 60ms}, {3, 200ms}};
    std::vector<std::int64_t> asked;
    outlet.set_presentation_delay_source([&](aa::core::Nanoseconds content) {
        asked.push_back(content.count);
        const auto found = hold.find(content.count);
        return found == hold.end() ? std::chrono::nanoseconds{120ms} : found->second;
    });
    EXPECT_EQ(outlet.presentation_delay_for(aa::core::Nanoseconds{7}), 120ms);
    const auto complete = [&](Milliseconds wait) {
        const auto received = pair.value().consumer.receive(wait);
        return received && received.value() == aa::ipc::ReceiveStatus::complete;
    };
    const auto frame = [](std::uint64_t n) {
        return p::MessageHeader{p::ChannelRole::video, n, aa::core::Nanoseconds{static_cast<std::int64_t>(n)}};
    };
    ASSERT_TRUE(outlet.on_message({frame(1), wiredtest::kVideoIdr})); // due +120
    EXPECT_EQ(asked.back(), 1);                                        // asked for its own timestamp
    now += 10ms;
    ASSERT_TRUE(outlet.on_message({frame(2), wiredtest::kVideoIdr})); // 60, slewed: 120 - 5 = 115, due +125
    now += 110ms;                                                     // t = 120
    ASSERT_TRUE(outlet.service_pending());
    ASSERT_TRUE(complete(Milliseconds{500}));
    EXPECT_EQ(pair.value().consumer.access_unit().timestamp_ns, 1U);
    EXPECT_FALSE(complete(Milliseconds{20}));
    now += 5ms;                                                       // t = 125
    ASSERT_TRUE(outlet.service_pending());
    ASSERT_TRUE(complete(Milliseconds{500}));
    EXPECT_EQ(pair.value().consumer.access_unit().timestamp_ns, 2U);
    ASSERT_TRUE(outlet.on_message({frame(3), wiredtest::kVideoIdr})); // 200: due t = 325
    now += 199ms;
    ASSERT_TRUE(outlet.service_pending());
    EXPECT_FALSE(complete(Milliseconds{20}));
    now += 1ms;
    ASSERT_TRUE(outlet.service_pending());
    ASSERT_TRUE(complete(Milliseconds{500}));
    EXPECT_EQ(pair.value().consumer.access_unit().timestamp_ns, 3U);
}

// Neon P1-1: when the offset drops (a burst peak ageing out, a re-anchor) the
// frames after the drop must not be pinned behind the last held frame's due -
// a ~drop-long freeze, then a burst, and an A/V excursion of (drop - frame
// period). With the applied hold slewing down at half rate every frame is
// released on its own, at least half a frame period after the previous one.
TEST(WiredReceiver, PresentationDelayDownwardStepNeverPinsFrames) {
    using namespace std::chrono_literals;
    auto now = std::chrono::steady_clock::time_point{} + 600s;
    VideoOutlet outlet{[](const std::string&) {}};
    VideoOutlet::IdrRecoveryHooks hooks;
    hooks.clock = [&] { return now; };
    outlet.set_idr_recovery(std::move(hooks));
    auto pair = videotest::make_pair({});
    ASSERT_TRUE(pair);
    outlet.install(std::move(pair.value().producer));
    std::chrono::nanoseconds hold = 295ms;
    outlet.set_presentation_delay_source([&](aa::core::Nanoseconds) { return hold; });
    std::vector<std::chrono::steady_clock::time_point> released;
    const auto drain = [&] {
        for (;;) {
            const auto received = pair.value().consumer.receive(Milliseconds{0});
            if (!received || received.value() != aa::ipc::ReceiveStatus::complete) { break; }
            released.push_back(now);
        }
    };
    // 30 fps for 3 s; the source drops 295 -> 120 ms after 1 s.
    const auto period = std::chrono::nanoseconds{33'333'333};
    auto next_frame = now;
    std::uint64_t n = 0;
    for (auto end = now + 3s; now < end; now += 1ms) {
        if (now >= next_frame) {
            if (n == 30) { hold = 120ms; }
            ASSERT_TRUE(outlet.on_message({p::MessageHeader{p::ChannelRole::video, ++n,
                aa::core::Nanoseconds{static_cast<std::int64_t>(n)}}, wiredtest::kVideoIdr}));
            next_frame += period;
        }
        ASSERT_TRUE(outlet.service_pending());
        drain();
    }
    ASSERT_GT(released.size(), 70U);
    for (std::size_t i = 1; i < released.size(); ++i) {
        EXPECT_GE(released[i] - released[i - 1], period / 2 - 2ms) << "frame " << i;
    }
}

// Neon P1-2 / DeepSeek R1: a hold above the cap is clamped, never silently:
// every frame released with a capped hold is counted and logged (at release,
// from the audio known then; Neon P3 round 4).
TEST(WiredReceiver, PresentationDelayCapIsCountedAndLogged) {
    using namespace std::chrono_literals;
    auto now = std::chrono::steady_clock::time_point{} + 800s;
    std::vector<std::string> media;
    VideoOutlet outlet{[](const std::string&) {}, [&](std::string_view, const std::string& line) {
        media.push_back(line);
    }};
    VideoOutlet::IdrRecoveryHooks hooks;
    hooks.clock = [&] { return now; };
    outlet.set_idr_recovery(std::move(hooks));
    auto pair = videotest::make_pair({});
    ASSERT_TRUE(pair);
    outlet.install(std::move(pair.value().producer));
    outlet.set_presentation_delay_source([](aa::core::Nanoseconds) { return std::chrono::nanoseconds{600ms}; });
    ASSERT_TRUE(outlet.on_message({p::MessageHeader{p::ChannelRole::video, 1, aa::core::Nanoseconds{1}},
                                   wiredtest::kVideoIdr}));
    EXPECT_EQ(outlet.capped_holds(), 0U);
    now += 399ms;
    ASSERT_TRUE(outlet.release_held());
    EXPECT_EQ(outlet.capped_holds(), 0U);
    now += 1ms;
    ASSERT_TRUE(outlet.release_held());
    EXPECT_EQ(outlet.capped_holds(), 1U);
    EXPECT_NE(std::find_if(media.begin(), media.end(), [](const std::string& line) {
        return line.find("{\"event\":\"video_hold_capped\",\"requested_ms\":600,\"cap_ms\":400,") != std::string::npos;
    }), media.end());
}

// F12 / N4: a replacement consumer does not receive frames held for the old one.
TEST(WiredReceiver, PresentationDelayDropsHeldFramesWhenTheConsumerIsReplaced) {
    using namespace std::chrono_literals;
    auto now = std::chrono::steady_clock::time_point{} + 500s;
    VideoOutlet outlet{[](const std::string&) {}};
    VideoOutlet::IdrRecoveryHooks hooks;
    hooks.clock = [&] { return now; };
    outlet.set_idr_recovery(std::move(hooks));
    auto first = videotest::make_pair({});
    ASSERT_TRUE(first);
    outlet.install(std::move(first.value().producer));
    outlet.set_presentation_delay(120ms);
    ASSERT_TRUE(outlet.on_message({p::MessageHeader{p::ChannelRole::video, 1, aa::core::Nanoseconds{1}},
                                   wiredtest::kVideoIdr}));
    EXPECT_EQ(outlet.delayed_units(), 1U);
    auto second = videotest::make_pair({});
    ASSERT_TRUE(second);
    outlet.install(std::move(second.value().producer));
    EXPECT_EQ(outlet.delayed_units(), 0U);
}

} // namespace

namespace {

// Window 12 at 349.5 s: a Wi-Fi stall blocked the session's outbound send for
// ~90 ms, the runtime skipped service_pending() (it may make session sends)
// and held frames left 89 ms late (+103 ms A/V). release_held() releases due
// frames with no session I/O; an IDR request a release triggers (here a
// backpressure overflow) waits for the next service_pending().
TEST(WiredReceiver, ReleaseHeldNeedsNoSessionAndDefersItsIdrRequest) {
    using namespace std::chrono_literals;
    auto now = std::chrono::steady_clock::time_point{} + 700s;
    std::size_t idr_requests = 0;
    VideoOutlet outlet{[](const std::string&) {}};
    outlet.set_idr_recovery({
        [] { return true; },
        [&idr_requests]() -> aa::core::Result<void> { ++idr_requests; return {}; },
        [&now] { return now; },
    });
    auto pair = videotest::make_pair({});
    ASSERT_TRUE(pair);
    bool force_would_block = false;
    pair.value().producer.set_datagram_send_for_test(
        [&force_would_block](int fd, const void* buf, std::size_t len, int flags,
                             int& out_errno) -> std::ptrdiff_t {
            if (force_would_block) { out_errno = EAGAIN; return -1; }
            const auto sent = ::send(fd, buf, len, flags);
            out_errno = (sent < 0) ? errno : 0;
            return sent;
        });
    outlet.install(std::move(pair.value().producer));
    outlet.set_presentation_delay(120ms);
    const auto profile = p::VideoProfile{1920, 1080, 60, p::VideoCodec::h265};
    p::MessageHeader hdr{p::ChannelRole::video, 1, {100}};
    hdr.video_profile = profile;
    hdr.video_session = 1;
    hdr.video_generation = 1;
    ASSERT_TRUE(outlet.on_message({hdr, make_h265_au(true, 16 * 1024, std::byte{0x10})}));
    now += 120ms;
    ASSERT_TRUE(outlet.release_held());
    ASSERT_TRUE(receive_complete_au(pair.value().consumer).has_value());
    force_would_block = true;
    const auto chunk = make_h265_au(false, 100 * 1024, std::byte{0x22});
    const auto budget = aa::ipc::recommended_backpressure_budget(profile);
    const std::size_t overflow_burst = budget.max_bytes / chunk.size() + 1U;
    for (std::size_t i = 0; i < overflow_burst; ++i) {
        ++hdr.sequence;
        ASSERT_TRUE(outlet.on_message({hdr, chunk}));
    }
    now += 120ms;
    ASSERT_TRUE(outlet.release_held()); // overflows: the IDR request waits
    EXPECT_EQ(idr_requests, 0U);
    EXPECT_FALSE(outlet.has_pending());
    ASSERT_TRUE(outlet.service_pending());
    EXPECT_EQ(idr_requests, 1U);
}

} // namespace

namespace {

// Neon P1 #2 (round 4): release_held() defers the IDR request a waiting_idr
// drop makes. When the batch it releases also carries the keyframe, the
// episode closes there, and the deferred request is obsolete: dispatching it
// later reopened a phantom waiting_idr episode and sent a spurious request.
TEST(WiredReceiver, ReleaseHeldKeyframeInTheBatchCancelsTheDeferredIdrRequest) {
    using namespace std::chrono_literals;
    auto now = std::chrono::steady_clock::time_point{} + 900s;
    std::size_t idr_requests = 0;
    std::vector<std::string> logs;
    VideoOutlet outlet{[&](const std::string& line) { logs.push_back(line); }};
    outlet.set_idr_recovery({
        [] { return true; },
        [&idr_requests]() -> aa::core::Result<void> { ++idr_requests; return {}; },
        [&now] { return now; },
    });
    auto pair = videotest::make_pair({});
    ASSERT_TRUE(pair);
    outlet.install(std::move(pair.value().producer));
    outlet.set_presentation_delay(120ms);
    now += 2s; // past the IDR startup grace: a dropped non-IDR asks for one
    const auto profile = p::VideoProfile{1920, 1080, 60, p::VideoCodec::h265};
    p::MessageHeader hdr{p::ChannelRole::video, 1, {100}};
    hdr.video_profile = profile;
    hdr.video_session = 1;
    hdr.video_generation = 1;
    ASSERT_TRUE(outlet.on_message({hdr, make_h265_au(false, 1024, std::byte{0x22})})); // non-IDR
    ++hdr.sequence;
    ASSERT_TRUE(outlet.on_message({hdr, make_h265_au(true, 1024, std::byte{0x10})}));  // IDR
    now += 120ms;
    ASSERT_TRUE(outlet.release_held());
    ASSERT_TRUE(receive_complete_au(pair.value().consumer).has_value());
    const auto waits_before = std::count_if(logs.begin(), logs.end(), [](const std::string& line) {
        return line.find("\"event\":\"idr_wait_started\"") != std::string::npos;
    });
    ASSERT_TRUE(outlet.service_pending());
    EXPECT_EQ(idr_requests, 0U);
    const auto waits_after = std::count_if(logs.begin(), logs.end(), [](const std::string& line) {
        return line.find("\"event\":\"idr_wait_started\"") != std::string::npos;
    });
    EXPECT_EQ(waits_after, waits_before);
}

TEST(WiredReceiver, VideoProfileIsStampedAtIngressDespiteLateRelease) {
    using namespace std::chrono_literals;
    auto now = std::chrono::steady_clock::time_point{10s};
    std::vector<std::string> profiles;
    VideoOutlet outlet{[&](const std::string& line) {
        if (line.starts_with("{\"event\":\"video_profile\",")) { profiles.push_back(line); }
    }};
    VideoOutlet::IdrRecoveryHooks hooks;
    hooks.clock = [&] { return now; };
    outlet.set_idr_recovery(std::move(hooks));
    auto pair = videotest::make_pair({});
    ASSERT_TRUE(pair);
    outlet.install(std::move(pair.value().producer));

    p::MessageHeader header{p::ChannelRole::video, 1, aa::core::Nanoseconds{1}};
    header.video_profile = p::VideoProfile{1280, 720, 30};
    header.video_session = 1;
    header.video_generation = 1;
    ASSERT_TRUE(outlet.on_message({header, wiredtest::kVideoIdr}));
    ASSERT_TRUE(pair.value().consumer.receive(Milliseconds{500}));
    ASSERT_EQ(profiles.size(), 1u);

    outlet.set_max_presentation_delay(700ms);
    outlet.set_presentation_delay(700ms);
    now += 1s;
    header.video_profile = p::VideoProfile{1280, 720, 60};
    ASSERT_TRUE(outlet.on_message({header, wiredtest::kVideoIdr}));
    EXPECT_EQ(profiles.size(), 2u);

    // Skip checkpoints until well past the nominal hold plus log margin.
    now += 1500ms;
    ASSERT_TRUE(outlet.release_held());
    EXPECT_EQ(outlet.late_releases(), 1u);
    ASSERT_TRUE(pair.value().consumer.receive(Milliseconds{500}));
    ASSERT_EQ(profiles.size(), 2u);
    EXPECT_NE(profiles.back().find("\"fps\":60"), std::string::npos);
    EXPECT_NE(profiles.back().find("\"ingress_ns\":11000000000"), std::string::npos);

    ASSERT_TRUE(outlet.on_message({header, wiredtest::kVideoIdr}));
    EXPECT_EQ(profiles.size(), 2u);
    header.video_generation = 2;
    ASSERT_TRUE(outlet.on_message({header, wiredtest::kVideoIdr}));
    EXPECT_EQ(profiles.size(), 3u);
}

// Window 13: a frame that leaves more than 20 ms after its due is counted and
// logged (video_release_late), so the next window shows any release stall.
TEST(WiredReceiver, LateReleaseIsCountedAndLogged) {
    using namespace std::chrono_literals;
    auto now = std::chrono::steady_clock::time_point{} + 1000s;
    std::vector<std::string> media;
    VideoOutlet outlet{[](const std::string&) {}, [&](std::string_view, const std::string& line) {
        media.push_back(line);
    }};
    VideoOutlet::IdrRecoveryHooks hooks;
    hooks.clock = [&] { return now; };
    outlet.set_idr_recovery(std::move(hooks));
    auto pair = videotest::make_pair({});
    ASSERT_TRUE(pair);
    outlet.install(std::move(pair.value().producer));
    outlet.set_presentation_delay(120ms);
    ASSERT_TRUE(outlet.on_message({p::MessageHeader{p::ChannelRole::video, 1, aa::core::Nanoseconds{1}},
                                   wiredtest::kVideoIdr}));
    now += 125ms; // 5 ms late: fine
    ASSERT_TRUE(outlet.release_held());
    EXPECT_EQ(outlet.late_releases(), 0U);
    ASSERT_TRUE(outlet.on_message({p::MessageHeader{p::ChannelRole::video, 2, aa::core::Nanoseconds{2}},
                                   wiredtest::kVideoIdr}));
    now += 205ms; // 85 ms late, as in window 13
    ASSERT_TRUE(outlet.release_held());
    EXPECT_EQ(outlet.late_releases(), 1U);
    EXPECT_NE(std::find_if(media.begin(), media.end(), [](const std::string& line) {
        return line.find("{\"event\":\"video_release_late\",\"late_ms\":85,") != std::string::npos;
    }), media.end());
}

// Window 14: the owner's checkpoint went 35-90 ms without running every ~2 s,
// and ~270 held frames left more than 20 ms after their due. The wireless
// outlet now releases held frames on a timer of its own: with no
// release_held() call at all (an owner thread that never reaches a
// checkpoint), every frame still reaches the consumer soon after its arrival
// + hold. The last frames have no later arrival to release them, so only the
// timer can. Report real-clock lateness for local comparison. CI checks
// delivery and no early release independently of host scheduling jitter.
TEST(WiredReceiver, ReleaseTimerReleasesHeldFramesWithoutACheckpoint) {
    using namespace std::chrono_literals;
    using Clock = std::chrono::steady_clock;
    VideoOutlet outlet{[](const std::string&) {}, [](std::string_view, const std::string&) {}};
    auto pair = videotest::make_pair({});
    ASSERT_TRUE(pair);
    outlet.install(std::move(pair.value().producer));
    constexpr auto kHold = 40ms;
    constexpr std::size_t kFrames = 40;
    outlet.set_presentation_delay(kHold);
    outlet.start_release_timer();
    std::vector<Clock::time_point> arrived(kFrames + 1);
    std::vector<Clock::time_point> received(kFrames + 1);
    // Bounded: a timer that never releases fails the test instead of hanging it.
    const auto give_up = Clock::now() + 5s;
    std::jthread consumer([&] {
        std::size_t got = 0;
        while (got < kFrames && Clock::now() < give_up) {
            const auto step = pair.value().consumer.receive(Milliseconds{20});
            if (!step && step.error().code() == aa::ErrorCode::timeout) { continue; }
            if (!step) { return; }
            if (step.value() != aa::ipc::ReceiveStatus::complete) { continue; }
            const auto frame = pair.value().consumer.access_unit().frame;
            if (frame >= 1 && frame <= kFrames) { received[frame] = Clock::now(); ++got; }
        }
    });
    for (std::uint64_t k = 1; k <= kFrames; ++k) {
        arrived[k] = Clock::now();
        ASSERT_TRUE(outlet.on_message({p::MessageHeader{p::ChannelRole::video, k, aa::core::Nanoseconds{
                                           static_cast<std::int64_t>(k)}}, wiredtest::kVideoIdr}));
        std::this_thread::sleep_for(k % 4 == 0 ? 37ms : 3ms); // grouped, as the A26 sends
    }
    consumer.join();
    std::vector<double> late_ms;
    for (std::size_t k = 1; k <= kFrames; ++k) {
        ASSERT_NE(received[k], Clock::time_point{}) << "frame " << k << " never reached the consumer";
        late_ms.push_back(std::chrono::duration<double, std::milli>(received[k] - (arrived[k] + kHold)).count());
    }
    std::sort(late_ms.begin(), late_ms.end());
    std::printf("release lateness ms: p50 %.2f p90 %.2f max %.2f\n", late_ms[late_ms.size() / 2],
                late_ms[late_ms.size() * 9 / 10], late_ms.back());
    EXPECT_GE(late_ms.front(), -1.0) << "a frame left before its due";
    outlet.close();
}

// Round 6, Neon P2-2: a delivery error the timer latches is surfaced by the
// next entry point the session calls (here on_message), before anything held
// after the failed frame is released; reset() and install() drop a stale one,
// so it never fails a later session or consumer.
TEST(WiredReceiver, ReleaseTimerErrorIsSurfacedFirstAndClearedByResetAndInstall) {
    using namespace std::chrono_literals;
    std::atomic<std::int64_t> now_ms{0};
    std::atomic<unsigned> drops{0};
    VideoOutlet outlet{[](const std::string&) {},
        [&](std::string_view kind, const std::string& line) {
            if (kind == "video_dropped" && line.find("release_error") != std::string::npos) {
                ++drops;
                throw std::bad_alloc{}; // a diagnostic sink cannot kill the release thread
            }
        }};
    outlet.set_idr_recovery({{}, {}, [&] {
        return std::chrono::steady_clock::time_point{std::chrono::milliseconds{now_ms.load()}};
    }});
    auto pair = videotest::make_pair({});
    ASSERT_TRUE(pair);
    outlet.install(std::move(pair.value().producer));
    outlet.set_presentation_delay(10ms);
    outlet.start_release_timer();
    const auto latch = [&](std::uint64_t base) {
        // An empty access unit is refused by the producer (invalid_argument).
        ASSERT_TRUE(outlet.on_message({p::MessageHeader{p::ChannelRole::video, base, aa::core::Nanoseconds{1}},
                                       std::vector<std::byte>{}}));
        ASSERT_TRUE(outlet.on_message({p::MessageHeader{p::ChannelRole::video, base + 1, aa::core::Nanoseconds{2}},
                                       wiredtest::kVideoIdr}));
        // Advance only once both frames are queued, regardless of producer
        // scheduling. The timer fails the first and holds the second.
        ASSERT_EQ(outlet.delayed_units(), 2U);
        now_ms += 10;
        const auto until = std::chrono::steady_clock::now() + 2s;
        while (outlet.delayed_units() > 1 && std::chrono::steady_clock::now() < until) {
            std::this_thread::sleep_for(1ms);
        }
        EXPECT_EQ(outlet.delayed_units(), 1U) << "released past the failed frame";
    };
    ASSERT_NO_FATAL_FAILURE(latch(1));
    const auto drop_deadline = std::chrono::steady_clock::now() + 2s;
    while (drops.load() == 0 && std::chrono::steady_clock::now() < drop_deadline) {
        std::this_thread::sleep_for(1ms);
    }
    EXPECT_EQ(drops.load(), 1U);
    const auto surfaced = outlet.on_message({p::MessageHeader{p::ChannelRole::video, 3, aa::core::Nanoseconds{3}},
                                             wiredtest::kVideoIdr});
    ASSERT_FALSE(surfaced);
    EXPECT_EQ(surfaced.error().code(), aa::ErrorCode::invalid_argument);
    EXPECT_TRUE(outlet.release_held()) << "surfaced once";

    outlet.reset();
    ASSERT_NO_FATAL_FAILURE(latch(10));
    outlet.reset(); // a session retired before the checkpoint saw it
    EXPECT_TRUE(outlet.release_held()) << "stale timer error survived reset()";
    EXPECT_TRUE(outlet.service_pending());

    ASSERT_NO_FATAL_FAILURE(latch(20));
    auto replacement = videotest::make_pair({});
    ASSERT_TRUE(replacement);
    outlet.install(std::move(replacement.value().producer));
    EXPECT_TRUE(outlet.release_held()) << "stale timer error survived install()";
    outlet.close();
}

TEST(WiredReceiver, ReleaseTimerLatchesDelaySourceExceptionAndCanRestart) {
    using namespace std::chrono_literals;
    std::atomic<bool> throw_on_lookup{false};
    std::atomic<bool> logged{false};
    VideoOutlet outlet{[](const std::string&) {},
        [&](std::string_view kind, const std::string&) {
            if (kind == "video_release_timer_error") {
                EXPECT_EQ(outlet.delayed_units(), 1U); // sink runs outside the outlet lock
                logged = true;
            }
        }};
    outlet.set_presentation_delay_source([&](aa::core::Nanoseconds) {
        if (throw_on_lookup) { throw std::bad_alloc{}; }
        return 1s;
    });
    const auto hold = [&] {
        ASSERT_TRUE(outlet.on_message({p::MessageHeader{p::ChannelRole::video, 1, aa::core::Nanoseconds{1}},
                                       wiredtest::kVideoIdr}));
    };
    outlet.start_release_timer();
    outlet.stop_release_timer();
    outlet.stop_release_timer();

    ASSERT_NO_FATAL_FAILURE(hold());
    throw_on_lookup = true;
    outlet.start_release_timer();
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (!logged && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(1ms);
    }
    ASSERT_TRUE(logged);
    outlet.stop_release_timer();
    const auto error = outlet.release_held();
    ASSERT_FALSE(error);
    EXPECT_EQ(error.error().code(), aa::ErrorCode::internal);
    outlet.close();
}

} // namespace

// #255: phone pacing.
namespace {
using aa::wired_receiver::VideoContentClock;

constexpr std::int64_t kMs = 1'000'000;
constexpr std::int64_t kFrameUs = 33'333;

// A phone clock `ppm` fast of the receiver's over five minutes, frames
// delivered in bunches of five: after the warm-up the content time keeps the
// phone's cadence, is never after the arrival, and the envelope tracks the drift.
// The first bunch starts the mapping late and is worked off within the bound.
TEST(VideoContentClock, TracksDriftThroughBunchedArrivals) {
    for (const std::int64_t ppm : {-100, 0, 100}) {
        VideoContentClock clock;
        std::int64_t previous = 0;
        std::int64_t worst = 0;
        for (std::int64_t n = 0; n < 9'000; ++n) {
            const auto ideal = 7'000 * kMs + n * kFrameUs * 1'000; // undelayed arrival
            const auto arrival = 7'000 * kMs + (n / 5 * 5 + 4) * kFrameUs * 1'000 + n % 5;
            const auto phone = 131'170'409'245 + n * kFrameUs + n * kFrameUs * ppm / 1'000'000;
            const auto content = clock.map(static_cast<std::uint64_t>(phone), arrival);
            ASSERT_LE(content, arrival + VideoContentClock::kMaxLeadNs);
            if (n > 300) {
                ASSERT_LE(content, arrival);
                worst = std::max(worst, std::abs(content - ideal));
                ASSERT_NEAR(static_cast<double>(content - previous), kFrameUs * 1e3, 1e6) << n;
            }
            previous = content;
        }
        EXPECT_LE(worst, 3 * kMs) << ppm;
        EXPECT_EQ(clock.stats().resets, 0U);
        EXPECT_EQ(clock.stats().paced, 8'999U);
    }
}

// A late first frame is worked off at a quarter rate or more, and a path that becomes slower
// for good is followed once the window has passed.
TEST(VideoContentClock, RecoversFromALateStartAndFollowsASlowerPath) {
    VideoContentClock clock;
    std::int64_t content = 0;
    std::int64_t arrival = 0;
    for (std::int64_t n = 0; n < 600; ++n) {
        const auto ideal = 1'000 * kMs + n * kFrameUs * 1'000;
        arrival = ideal + (n == 0 ? 180 * kMs : n < 300 ? 0 : 40 * kMs);
        content = clock.map(static_cast<std::uint64_t>(1'000'000 + n * kFrameUs), std::max(arrival, 1'180 * kMs));
        if (n == 40 || n == 320) { EXPECT_LE(std::abs(content - ideal), kMs) << n; }
        if (n == 320) { EXPECT_EQ(clock.stats().lateness_ns / kMs, 40); }
    }
    EXPECT_LE(arrival - content, kMs);
    EXPECT_EQ(clock.stats().resets, 0U);
}

// Timestamps that cannot be trusted keep the arrival and restart the mapping;
// every stamp is later than the one before.
TEST(VideoContentClock, UntrustedTimestampsFallBackToTheArrival) {
    const auto steady = [](VideoContentClock& clock, std::uint64_t phone, std::int64_t arrival) {
        std::int64_t content = 0;
        for (int n = 0; n < 60; ++n) {
            content = clock.map(phone + static_cast<std::uint64_t>(n * kFrameUs), arrival + n * kFrameUs * 1'000);
        }
        return content;
    };
    struct Case final {
        std::uint64_t phone;
        std::int64_t arrival; // after the 60th frame
    };
    constexpr std::uint64_t kPhone = 5'000'000'000;
    constexpr std::int64_t kArrival = 9'000 * kMs;
    const std::uint64_t last = kPhone + static_cast<std::uint64_t>(59 * kFrameUs);
    for (const auto& c : {Case{0, 33 * kMs},                    // missing
                          Case{last, 33 * kMs},                 // repeated
                          Case{last - 500'000, 33 * kMs},       // backward
                          Case{last + 2'000'000, 33 * kMs},     // forward jump
                          Case{last + 3'600'000'000, 33 * kMs}, // implausible step
                          Case{last + 33'333, 2'500 * kMs},     // later than any link delay
                          Case{last + 6'000'000, 6'000 * kMs}}) { // a silence past the window
        VideoContentClock clock;
        const auto before = steady(clock, kPhone, kArrival);
        const auto arrival = kArrival + 59 * kFrameUs * 1'000 + c.arrival;
        const auto content = clock.map(c.phone, arrival);
        // (A step keeps the phone's spacing after the frame before it.)
        EXPECT_GE(content, arrival);
        EXPECT_LE(content, arrival + (c.phone == last + 2'000'000 ? kMs : 0));
        EXPECT_GT(content, before);
        EXPECT_EQ(clock.stats().resets, 1U);
        // The next frames are paced again.
        const auto again = steady(clock, 77'000'000, arrival + 33 * kMs);
        EXPECT_EQ(again, arrival + 33 * kMs + 59 * kFrameUs * 1'000);
    }
    // A pause shorter than the window keeps the mapping; a frame late after it
    // is still placed by its own time.
    VideoContentClock clock;
    const auto before = steady(clock, kPhone, kArrival);
    EXPECT_EQ(clock.map(last + 3'000'000, before + 3'100 * kMs), before + 3'000 * kMs);
    EXPECT_EQ(clock.stats().resets, 0U);
    // reset() forgets the mapping, not the order of the stamps.
    const auto late = clock.map(last + 3'033'333, before + 3'040 * kMs);
    clock.reset();
    EXPECT_EQ(clock.map(1, late - kMs), late + 1);
    EXPECT_EQ(clock.stats().resets, 1U);
}

TEST(VideoContentClock, PhoneCounterWrapAndEqualArrivalsKeepOrder) {
    VideoContentClock clock;
    std::uint64_t phone = UINT64_MAX - 100'000;
    std::int64_t previous = 0;
    for (std::int64_t n = 0; n < 10; ++n) {
        const auto content = clock.map(phone, 4'000 * kMs + n * kFrameUs * 1'000);
        EXPECT_EQ(content, 4'000 * kMs + n * kFrameUs * 1'000);
        previous = content;
        phone += static_cast<std::uint64_t>(kFrameUs); // wraps
    }
    EXPECT_EQ(clock.stats().resets, 0U);
    for (int n = 0; n < 5; ++n) { // no phone times, one arrival time
        const auto content = clock.map(0, previous);
        EXPECT_GT(content, previous - 1);
        EXPECT_LE(content, 4'000 * kMs + 9 * kFrameUs * 1'000 + n + 1);
        previous = content;
    }
}

// The stamps a steady 2 s stream, then `burst` frames in one arrival, then 8 s
// of on-time frames get. The burst starts `silence` after the last frame, its
// first phone time `jump` after the last one's.
struct Reanchor final {
    std::vector<std::int64_t> gaps{}; // of the burst and what follows
    std::int64_t lead{};              // the most content - arrival after the steady part
    std::int64_t settled{};           // after 3 s, the most |content - arrival|
    std::uint64_t resets{};
};
[[nodiscard]] Reanchor reanchor(std::int64_t frame_us, int burst, std::int64_t silence_ms, std::int64_t jump_us) {
    VideoContentClock clock;
    Reanchor out;
    std::uint64_t phone = 5'000'000'000;
    std::int64_t arrival = 9'000 * kMs;
    std::int64_t previous = 0;
    for (std::int64_t n = 0; n * frame_us < 2'000'000; ++n) {
        previous = clock.map(phone, arrival);
        phone += static_cast<std::uint64_t>(frame_us);
        arrival += frame_us * 1'000;
    }
    arrival += (silence_ms * 1'000 - frame_us) * 1'000;
    phone += static_cast<std::uint64_t>(jump_us - frame_us);
    const auto start = arrival;
    for (std::int64_t n = 0; n * frame_us < 8'000'000; ++n) {
        const auto content = clock.map(phone, arrival);
        out.gaps.push_back(content - previous);
        out.lead = std::max(out.lead, content - arrival);
        if (arrival - start > 3'000 * kMs) { out.settled = std::max(out.settled, std::abs(content - arrival)); }
        previous = content;
        phone += static_cast<std::uint64_t>(frame_us);
        if (n + 1 >= burst) { arrival += frame_us * 1'000; }
    }
    out.resets = clock.stats().resets;
    return out;
}

// A burst that ends a silence longer than the window, or that a forward step of
// the phone's clock precedes, restarts the mapping and keeps most of the phone's
// spacing; the extra delay is bounded and gone within 3 s.
TEST(VideoContentClock, ReanchoredBurstsKeepACadenceAndTheDelayGoesAway) {
    for (const std::int64_t frame : {16'667, 33'333}) {
        for (const int burst : {1, 6, 60}) {
            for (const auto& r : {reanchor(frame, burst, 4'200, frame),            // late video after a drought
                                  reanchor(frame, burst, 4'200, 4'200'000),        // on-time silence
                                  reanchor(frame, burst, 5, 450'000 + frame)}) { // the phone's clock steps
                EXPECT_EQ(r.resets, 1U);
                EXPECT_LE(r.lead, VideoContentClock::kMaxLeadNs);
                EXPECT_LE(r.settled, kMs);
                for (std::size_t i = 1; i < r.gaps.size(); ++i) {
                    EXPECT_LE(r.gaps[i], frame * 1'000 * 9 / 8 + 1) << i;
                    if (burst <= 6) { EXPECT_GE(r.gaps[i], frame * 1'000 / 3) << i; }
                    else { EXPECT_GT(r.gaps[i], 1) << i; } // squeezed, not collapsed
                }
            }
        }
    }
    // A step alone: no hitch at all.
    for (const auto gap : reanchor(33'333, 1, 33, 483'333).gaps) { EXPECT_LE(std::abs(gap - 33'333'000), 400'000); }
}

// A path that becomes 180 ms slower for good: when the window expires the
// content moves over at the bounded rate, at 60 fps never by a visible step.
TEST(VideoContentClock, ASlowerPathIsFollowedAtABoundedRate) {
    VideoContentClock clock;
    std::int64_t previous = 0;
    std::int64_t widest = 0;
    std::int64_t late = 0;
    for (std::int64_t n = 0; n < 900; ++n) {
        const auto arrival = 1'000 * kMs + n * 16'667'000 + (n < 200 ? 0 : 180 * kMs);
        const auto content = clock.map(static_cast<std::uint64_t>(1'000'000 + n * 16'667), arrival);
        if (n > 0) { widest = std::max(widest, content - previous); }
        previous = content;
        late = arrival - content;
    }
    EXPECT_GT(widest, 18 * kMs);
    EXPECT_LE(widest, 16'667'000 * 9 / 8 + 1);
    EXPECT_LE(late, kMs);
    EXPECT_EQ(clock.stats().resets, 0U);
}

struct PacedOutlet final {
    std::chrono::steady_clock::time_point now{std::chrono::seconds{900}};
    std::vector<std::string> media{};
    VideoOutlet outlet{[](const std::string&) {}, [this](std::string_view, const std::string& line) {
        media.push_back(line);
    }};
    std::vector<std::pair<std::int64_t, std::int64_t>> released{}; // stamp, time (ns)
    std::uint64_t sequence{};
    std::optional<std::uint64_t> generation{1};
    std::optional<videotest::Pair> pair{};
    bool blocked{}; // sends fail with EAGAIN while set

    std::vector<std::uint32_t> budgets;
    explicit PacedOutlet(bool pacing, bool deadlines = false) {
        VideoOutlet::IdrRecoveryHooks hooks;
        hooks.clock = [this] { return now; };
        outlet.set_idr_recovery(std::move(hooks));
        outlet.set_phone_pacing(pacing);
        auto made = videotest::make_pair({.presentation_deadlines = deadlines});
        if (!made) { std::abort(); }
        made.value().producer.set_datagram_send_for_test(
            [this](int fd, const void* buf, std::size_t len, int flags, int& out_errno) -> std::ptrdiff_t {
                if (blocked) { out_errno = EAGAIN; return -1; }
                const auto sent = ::send(fd, buf, len, flags);
                out_errno = (sent < 0) ? errno : 0;
                return sent;
            });
        pair.emplace(std::move(made.value()));
        outlet.install(std::move(pair->producer));
    }
    [[nodiscard]] std::int64_t ns() const {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count();
    }
    void drain() {
        for (;;) {
            const auto received = pair->consumer.receive(Milliseconds{0});
            if (!received || received.value() != aa::ipc::ReceiveStatus::complete) { return; }
            budgets.push_back(pair->consumer.access_unit().presentation_budget_ns);
            released.emplace_back(static_cast<std::int64_t>(pair->consumer.access_unit().timestamp_ns), ns());
        }
    }
    // `dispatch_ns`: how long ago the session stamped it.
    void frame(std::uint64_t phone_us, std::int64_t dispatch_ns = 0,
               std::span<const std::byte> payload = wiredtest::kVideoIdr) {
        p::MessageHeader header{p::ChannelRole::video, ++sequence, aa::core::Nanoseconds{ns() - dispatch_ns}};
        header.video_session = 3;
        header.video_generation = generation;
        header.peer_timestamp_us = phone_us;
        ASSERT_TRUE(outlet.on_message({header, payload}));
        drain();
    }
    void advance(std::int64_t ms) {
        for (std::int64_t n = 0; n < ms; ++n) {
            now += std::chrono::milliseconds{1};
            ASSERT_TRUE(outlet.release_held());
            drain();
        }
    }
};

// Frames delivered in groups of five leave at the phone's cadence, each at its
// content time + hold, none after arrival + hold; with pacing off they leave in
// the groups they came in.
TEST(WiredReceiver, PhonePacingSpreadsGroupedArrivals) {
    using namespace std::chrono_literals;
    for (const bool pacing : {true, false}) {
        PacedOutlet f{pacing};
        f.outlet.set_presentation_delay(200ms);
        std::vector<std::int64_t> arrivals;
        std::uint64_t phone = 50'000'000;
        for (int group = 0; group < 40; ++group) {
            for (int n = 0; n < 5; ++n) {
                arrivals.push_back(f.ns());
                ASSERT_NO_FATAL_FAILURE(f.frame(phone));
                phone += 33'000;
            }
            ASSERT_NO_FATAL_FAILURE(f.advance(165));
        }
        ASSERT_NO_FATAL_FAILURE(f.advance(400));
        ASSERT_EQ(f.released.size(), arrivals.size());
        std::size_t bunched = 0;
        for (std::size_t i = 60; i < f.released.size(); ++i) {
            const auto gap = f.released[i].second - f.released[i - 1].second;
            if (pacing) {
                EXPECT_GE(gap, 32 * kMs) << i;
                EXPECT_LE(gap, 34 * kMs) << i;
                EXPECT_LE(f.released[i].second, arrivals[i] + 200 * kMs) << i;
                // The stamp is what the release counts from: the A/V pair sees it.
                EXPECT_LE(std::abs(f.released[i].second - f.released[i].first - 200 * kMs), kMs) << i;
                EXPECT_GT(f.released[i].first, f.released[i - 1].first) << i;
            }
            bunched += gap < 5 * kMs ? 1U : 0U;
        }
        if (pacing) {
            EXPECT_EQ(bunched, 0U);
            EXPECT_EQ(f.outlet.pacing_stats()->resets, 0U);
            const auto record = std::find_if(f.media.rbegin(), f.media.rend(), [](const std::string& line) {
                return line.find("\"event\":\"video_sent\"") != std::string::npos;
            });
            ASSERT_NE(record, f.media.rend());
            EXPECT_NE(record->find(",\"missed_slots\":0,\"pacing_resets\":0,\"lateness_ms\":"), std::string::npos);
        } else {
            EXPECT_GT(bunched, 100U);
            EXPECT_FALSE(f.outlet.pacing_stats());
            EXPECT_EQ(f.released.back().first, arrivals.back());
        }
        EXPECT_EQ(f.outlet.late_releases(), 0U);
        EXPECT_EQ(f.outlet.missed_slots(), 0U);
    }
}

// A drought longer than the hold but inside the freshness budget (the audio
// slot + 80 ms): the frames past their slot leave at once, in order and are
// counted as the link's lateness, not as late releases; the rest of the group
// keeps its slots. Nothing is dropped.
TEST(WiredReceiver, PhonePacingReleasesFramesPastTheirSlotAtOnce) {
    using namespace std::chrono_literals;
    PacedOutlet f{true};
    f.outlet.set_presentation_delay(120ms);
    std::uint64_t phone = 50'000'000;
    for (int n = 0; n < 60; ++n) {
        ASSERT_NO_FATAL_FAILURE(f.frame(phone));
        phone += 33'000;
        ASSERT_NO_FATAL_FAILURE(f.advance(33));
    }
    ASSERT_NO_FATAL_FAILURE(f.advance(198)); // seven frames' worth with the one above
    const auto before = f.released.size();
    ASSERT_EQ(before, 60U);
    const auto burst = f.ns();
    for (int n = 0; n < 7; ++n) {
        ASSERT_NO_FATAL_FAILURE(f.frame(phone)); // n is 198 - 33 n ms late
        phone += 33'000;
    }
    EXPECT_EQ(f.outlet.missed_slots(), 3U); // 198 .. 132 ms late
    ASSERT_EQ(f.released.size(), before + 3);
    for (std::size_t i = before; i < f.released.size(); ++i) { EXPECT_EQ(f.released[i].second, burst); }
    ASSERT_NO_FATAL_FAILURE(f.advance(300));
    ASSERT_EQ(f.released.size(), before + 7);
    for (std::size_t i = 1; i < f.released.size(); ++i) {
        EXPECT_GT(f.released[i].first, f.released[i - 1].first);
        if (i > before + 3) { EXPECT_EQ(f.released[i].second - f.released[i - 1].second, 33 * kMs); }
    }
    EXPECT_EQ(f.outlet.late_releases(), 0U);
    // A checkpoint that does not run still is one: an on-time frame released
    // 50 ms after its slot (inside the cutoff) is a late release.
    ASSERT_NO_FATAL_FAILURE(f.frame(phone + 267'000));
    f.now += 170ms;
    ASSERT_TRUE(f.outlet.release_held());
    f.drain();
    EXPECT_EQ(f.released.size(), before + 8);
    EXPECT_EQ(f.outlet.late_releases(), 1U);
}

TEST(VideoContentClock, PairedDeliveryConfirmsASustainedLateStep) {
    VideoContentClock clock;
    const auto frame = [&](int n, int delay) {
        const auto phone = 1'000'000 + n * 16'667;
        (void)clock.map(static_cast<std::uint64_t>(phone),
                        static_cast<std::int64_t>(phone + delay) * 1000, 0, true);
    };
    for (int n = 0; n < 60; ++n) { frame(n, 0); }
    for (int n = 60; n < 66; n += 2) {
        frame(n, 350'000);
        frame(n + 1, 350'000 - 16'667);
    }
    EXPECT_EQ(clock.stats().resets, 1U);
}

TEST(WiredReceiver, Run4GapPreservesDependentPictures) {
    using namespace std::chrono_literals;
    constexpr std::byte delta[]{std::byte{0}, std::byte{0}, std::byte{1}, std::byte{0x41}, std::byte{1}};
    // A fourth case sends too many stale references even within one second.
    struct Burst { int gap; int spacing_us; unsigned sent; };
    for (const auto [gap, spacing, sent] : {Burst{353, 16'667, 21}, Burst{1000, 16'667, 59},
                                           Burst{1500, 16'667, 0}, Burst{1000, 10'000, 64}}) {
        SCOPED_TRACE(gap);
        PacedOutlet f{true, true};
        f.outlet.set_presentation_delay(120ms);
        std::uint64_t phone = 50'000'000;
        for (int i = 0; i < 120; ++i) {
            if (i) { f.advance(spacing / 1000); f.now += std::chrono::microseconds{spacing % 1000}; }
            f.frame(phone);
            phone += static_cast<unsigned>(spacing);
        }
        f.advance(gap);
        for (int i = 0; i < gap * 1000 / spacing; ++i) {
            f.frame(phone, 0, delta);
            phone += static_cast<unsigned>(spacing);
        }
        f.advance(150);
        ASSERT_EQ(f.released.size(), 120U + sent);
        if (sent && sent < 64) {
            EXPECT_EQ(f.budgets[120], 200'000'000U);
            EXPECT_GT(f.released[120].second - f.released[120].first, f.budgets[120]);
            EXPECT_LE(f.released.back().second - f.released.back().first, f.budgets.back());
        }
        EXPECT_EQ(f.outlet.pacing_stats()->resets, 0U);
    }
}

// #411 review: the cutoff applies to every phone-paced frame, with the clock
// kept (no re-anchor below 2 s). Past the audio slot + 80 ms a frame is
// dropped at dispatch and the chain behind it waits for a self-configuring
// key; a late release (here the checkpoint) is held to the same rule.
TEST(WiredReceiver, PhonePacingDropsFramesPastTheirAudioAndResumesAtAKey) {
    using namespace std::chrono_literals;
    PacedOutlet f{true};
    f.outlet.set_presentation_delay(120ms);
    std::uint64_t phone = 50'000'000;
    for (int n = 0; n < 60; ++n) {
        ASSERT_NO_FATAL_FAILURE(f.frame(phone));
        phone += 33'000;
        ASSERT_NO_FATAL_FAILURE(f.advance(33));
    }
    ASSERT_NO_FATAL_FAILURE(f.advance(297));
    for (int n = 0; n < 10; ++n) {
        ASSERT_NO_FATAL_FAILURE(f.frame(phone)); // n is 297 - 33 n ms late
        phone += 33'000;
    }
    ASSERT_NO_FATAL_FAILURE(f.advance(300));
    // 297, 264 and 231 ms late: past the cutoff; the 7 after them depend on
    // them (late_video_reference), none shown.
    EXPECT_EQ(f.released.size(), 60U);
    const auto count = [&](std::string_view reason) {
        return std::count_if(f.media.begin(), f.media.end(), [&](const std::string& line) {
            return line.find("\"reason\":\"" + std::string{reason} + "\"") != std::string::npos;
        });
    };
    EXPECT_GE(count("late_video"), 1);
    EXPECT_EQ(f.outlet.pacing_stats()->resets, 0U);
    phone += 270'000; // on time again
    const std::vector<std::byte> key{std::byte{0}, std::byte{0}, std::byte{0}, std::byte{1}, std::byte{0x67},
                                     std::byte{1}, std::byte{0}, std::byte{0}, std::byte{0}, std::byte{1},
                                     std::byte{0x68}, std::byte{1}, std::byte{0}, std::byte{0}, std::byte{1},
                                     std::byte{0x65}, std::byte{1}};
    ASSERT_NO_FATAL_FAILURE(f.frame(phone, 0, key));
    phone += 33'000;
    for (int n = 0; n < 3; ++n) {
        ASSERT_NO_FATAL_FAILURE(f.advance(33));
        ASSERT_NO_FATAL_FAILURE(f.frame(phone));
        phone += 33'000;
    }
    ASSERT_NO_FATAL_FAILURE(f.advance(200));
    EXPECT_EQ(f.released.size(), 64U);
    // An on-time frame the checkpoint releases 300 ms late is past the cutoff too.
    ASSERT_NO_FATAL_FAILURE(f.frame(phone + 167'000));
    f.now += 300ms;
    ASSERT_TRUE(f.outlet.release_held());
    f.drain();
    EXPECT_EQ(f.released.size(), 64U);
    EXPECT_EQ(f.outlet.late_releases(), 0U);
}

// #256 review: the time a frame takes from the session to the outlet does not
// move its slot. The middle frame is admitted 45 ms after its arrival, the last
// one at once: both leave at their own slots, not together at 262 ms.
TEST(WiredReceiver, PhonePacingDeadlinesIgnoreTheDispatchDelay) {
    using namespace std::chrono_literals;
    PacedOutlet f{true};
    f.outlet.set_presentation_delay(200ms);
    const auto start = f.ns();
    ASSERT_NO_FATAL_FAILURE(f.frame(50'000'000));
    ASSERT_NO_FATAL_FAILURE(f.advance(62));
    ASSERT_NO_FATAL_FAILURE(f.frame(50'016'667, 45 * kMs)); // arrived 17 ms
    ASSERT_NO_FATAL_FAILURE(f.frame(50'033'334));
    ASSERT_NO_FATAL_FAILURE(f.advance(200));
    ASSERT_EQ(f.released.size(), 3U);
    EXPECT_EQ(f.released[0].second - start, 200 * kMs);
    EXPECT_EQ(f.released[1].second - start, 217 * kMs);
    EXPECT_EQ(f.released[2].second - start, 234 * kMs);
    EXPECT_EQ(f.outlet.missed_slots(), 0U);
    // One admitted past its slot leaves then, and the order holds.
    ASSERT_NO_FATAL_FAILURE(f.advance(50));
    ASSERT_NO_FATAL_FAILURE(f.frame(50'050'001, 250 * kMs));
    EXPECT_EQ(f.released.size(), 4U);
    EXPECT_EQ(f.outlet.missed_slots(), 1U);
}

TEST(WiredReceiver, PhonePacingCountsHoldsClippedByTheIngressDeadline) {
    using namespace std::chrono_literals;
    PacedOutlet f{true};
    const auto start = f.ns();
    f.outlet.set_presentation_delay_source([start](aa::core::Nanoseconds stamp) {
        return std::chrono::nanoseconds{stamp.count > start ? 400ms : 350ms};
    });
    ASSERT_NO_FATAL_FAILURE(f.frame(50'000'000));
    ASSERT_NO_FATAL_FAILURE(f.frame(50'033'000)); // same ingress, later content time
    ASSERT_NO_FATAL_FAILURE(f.advance(399));
    ASSERT_EQ(f.released.size(), 1U);
    EXPECT_EQ(f.released.front().second - start, 350 * kMs);
    EXPECT_EQ(f.outlet.capped_holds(), 0U);

    ASSERT_NO_FATAL_FAILURE(f.advance(1));
    ASSERT_EQ(f.released.size(), 2U);
    EXPECT_GT(f.released.back().first, start);
    EXPECT_EQ(f.released.back().second - start, 400 * kMs);
    EXPECT_EQ(f.outlet.capped_holds(), 1U);
    EXPECT_EQ(std::count_if(f.media.begin(), f.media.end(), [](const std::string& line) {
        return line.find("\"event\":\"video_hold_capped\",\"requested_ms\":400,\"cap_ms\":400,"
                         "\"capped_frames\":1}") != std::string::npos;
    }), 1);
}

// The same re-anchored bursts through the outlet: separate releases, none held
// past the cap, the ordinary hold again within 3 s. With a hold that leaves the
// cap no room the burst leaves together at the cap, as without a lead.
TEST(WiredReceiver, PhonePacingSpreadsReanchoredBurstsWithinTheHoldCap) {
    using namespace std::chrono_literals;
    for (const auto hold : {200ms, 350ms, 400ms}) {
        for (const bool step : {false, true}) {
            PacedOutlet f{true};
            f.outlet.set_presentation_delay(hold);
            std::uint64_t phone = 50'000'000;
            std::vector<std::int64_t> arrivals;
            const auto send = [&] {
                arrivals.push_back(f.ns());
                f.frame(phone);
                phone += 17'000;
            };
            for (int n = 0; n < 120; ++n) {
                ASSERT_NO_FATAL_FAILURE(send());
                ASSERT_NO_FATAL_FAILURE(f.advance(17));
            }
            if (step) { phone += 450'000; }
            else {
                // An on-time frame after idle needs a new least-delay window.
                ASSERT_NO_FATAL_FAILURE(f.advance(4'200));
                phone += 4'200'000;
            }
            for (int n = 0; n < 6; ++n) { ASSERT_NO_FATAL_FAILURE(send()); }
            for (int n = 0; n < 300; ++n) {
                ASSERT_NO_FATAL_FAILURE(f.advance(17));
                ASSERT_NO_FATAL_FAILURE(send());
            }
            ASSERT_NO_FATAL_FAILURE(f.advance(500));
            ASSERT_EQ(f.released.size(), arrivals.size());
            EXPECT_EQ(f.outlet.pacing_stats()->resets, 1U);
            std::size_t together = 0;
            for (std::size_t i = 121; i < f.released.size(); ++i) {
                const auto held = f.released[i].second - arrivals[i];
                EXPECT_LE(held, 400 * kMs) << i; // kMaxPresentationDelay
                EXPECT_GT(f.released[i].first, f.released[i - 1].first);
                together += f.released[i].second == f.released[i - 1].second ? 1U : 0U;
                if (hold == 200ms) { EXPECT_GE(f.released[i].second - f.released[i - 1].second, 7 * kMs) << i; }
                if (i > 120 + 6 + 180) { EXPECT_LE(held, std::chrono::nanoseconds{hold}.count() + kMs) << i; }
            }
            EXPECT_EQ(together, hold == 400ms ? 5U : 0U);
            EXPECT_EQ(f.outlet.late_releases(), 0U);
        }
    }
}

// #411 review round 4: whether a held recovery key will still be admitted is
// the dispatch rule itself, with the key's own hold. A fixed 300 ms hold with
// audio at 120 ms: the key is admitted until 380 ms; a zero hold there called
// it expired from 201 ms, and service_pending() asked for another IDR while it
// waited out its hold.
TEST(WiredReceiver, PhonePacingHeldRecoveryKeyIsJudgedWithItsOwnHold) {
    using namespace std::chrono_literals;
    PacedOutlet f{true};
    std::size_t requests = 0;
    VideoOutlet::IdrRecoveryHooks hooks;
    hooks.clock = [&f] { return f.now; };
    hooks.projecting = [] { return true; };
    hooks.request_idr = [&requests] { ++requests; return aa::core::Result<void>{}; };
    f.outlet.set_idr_recovery(std::move(hooks));
    f.outlet.set_presentation_delay(300ms);
    f.outlet.set_audio_slot_source(
        [](aa::core::Nanoseconds) { return std::optional<std::chrono::nanoseconds>{120ms}; });
    const auto step = [&](int ms) {
        for (int n = 0; n < ms; ++n) {
            f.now += 1ms;
            ASSERT_TRUE(f.outlet.service_pending());
            f.drain();
        }
    };
    const auto start = f.ns();
    const auto phone_now = [&] { return 50'000'000 + static_cast<std::uint64_t>((f.ns() - start) / 1'000); };
    for (int n = 0; n < 60; ++n) {
        ASSERT_NO_FATAL_FAILURE(f.frame(phone_now()));
        ASSERT_NO_FATAL_FAILURE(step(33));
    }
    ASSERT_NO_FATAL_FAILURE(step(400));
    ASSERT_EQ(f.released.size(), 60U);
    ASSERT_EQ(requests, 0U);
    // The next frame, 400 ms late (past 300 + 80 ms), retires the chain: one request.
    ASSERT_NO_FATAL_FAILURE(f.frame(phone_now() - 400'000));
    ASSERT_NO_FATAL_FAILURE(step(1));
    ASSERT_EQ(requests, 1U);
    ASSERT_EQ(f.released.size(), 60U);
    // The phone's fresh key 50 ms later waits out its 300 ms hold; requests
    // are allowed again 250 ms after the first.
    ASSERT_NO_FATAL_FAILURE(step(50));
    const std::vector<std::byte> key{std::byte{0}, std::byte{0}, std::byte{0}, std::byte{1}, std::byte{0x67},
                                     std::byte{1}, std::byte{0}, std::byte{0}, std::byte{0}, std::byte{1},
                                     std::byte{0x68}, std::byte{1}, std::byte{0}, std::byte{0}, std::byte{1},
                                     std::byte{0x65}, std::byte{1}};
    ASSERT_NO_FATAL_FAILURE(f.frame(phone_now(), 0, key));
    for (int n = 0; n < 3; ++n) {
        ASSERT_NO_FATAL_FAILURE(step(33));
        ASSERT_NO_FATAL_FAILURE(f.frame(phone_now()));
    }
    ASSERT_NO_FATAL_FAILURE(step(200)); // to 299 ms after the key
    EXPECT_EQ(requests, 1U);
    EXPECT_EQ(f.released.size(), 60U);
    ASSERT_NO_FATAL_FAILURE(step(400));
    EXPECT_EQ(requests, 1U);
    EXPECT_EQ(f.released.size(), 64U); // the key and its three dependants
}

// #411 review round 2: a new generation's first frame advances the stream
// epoch before the older stream's overdue frames leave. They still meet the
// cutoff, from the hold and on a socket retry: the expired one and the rest of
// its chain are dropped, and the new stream's chain is not retired.
TEST(WiredReceiver, PhonePacingCutoffSpansAGenerationChange) {
    using namespace std::chrono_literals;
    const std::vector<std::byte> key{std::byte{0}, std::byte{0}, std::byte{0}, std::byte{1}, std::byte{0x67},
                                     std::byte{1}, std::byte{0}, std::byte{0}, std::byte{0}, std::byte{1},
                                     std::byte{0x68}, std::byte{1}, std::byte{0}, std::byte{0}, std::byte{1},
                                     std::byte{0x65}, std::byte{1}};
    for (const bool pending : {false, true}) {
        PacedOutlet f{true};
        f.outlet.set_presentation_delay(120ms);
        std::uint64_t phone = 50'000'000;
        for (int n = 0; n < 30; ++n) {
            ASSERT_NO_FATAL_FAILURE(f.frame(phone));
            phone += 33'000;
            ASSERT_NO_FATAL_FAILURE(f.advance(33));
        }
        ASSERT_NO_FATAL_FAILURE(f.advance(200));
        ASSERT_EQ(f.released.size(), 30U) << pending;
        // Two more of the old stream, 80 ms apart: when the new generation
        // comes the first is 250 ms old (past 120 + 80 ms), the second only
        // 170 ms but it depends on the first.
        const auto old = phone + 200'000;
        ASSERT_NO_FATAL_FAILURE(f.frame(old));
        f.now += 80ms;
        ASSERT_NO_FATAL_FAILURE(f.frame(old + 80'000));
        if (pending) {
            // Unserviced until both are due; they leave together into a
            // blocked socket, inside its 67 ms queue age at the generation.
            f.now += 120ms;
            f.blocked = true;
            ASSERT_TRUE(f.outlet.release_held());
            ASSERT_EQ(f.outlet.pending_units(), 2U);
            f.now += 50ms;
        } else {
            f.now += 170ms;
            ASSERT_EQ(f.outlet.delayed_units(), 2U);
        }
        // The new generation's key arrives; then the socket unblocks.
        f.generation = 2;
        ASSERT_NO_FATAL_FAILURE(f.frame(90'000'000, 0, key));
        f.blocked = false;
        for (int n = 1; n <= 3; ++n) {
            ASSERT_NO_FATAL_FAILURE(f.advance(33));
            ASSERT_NO_FATAL_FAILURE(f.frame(90'000'000 + static_cast<std::uint64_t>(n) * 33'000));
        }
        ASSERT_NO_FATAL_FAILURE(f.advance(300));
        // Neither old frame is shown; the new key and its three dependants are.
        EXPECT_EQ(f.released.size(), 34U) << pending;
        EXPECT_EQ(f.outlet.pending_units(), 0U);
        EXPECT_EQ(f.outlet.delayed_units(), 0U);
    }
}

// #259: the cutoff is against same-content audio. While none is scheduled
// (no media audio playing) the same late burst is shown, not dropped.
TEST(WiredReceiver, PhonePacingShowsLateFramesWhileNoAudioIsScheduled) {
    using namespace std::chrono_literals;
    PacedOutlet f{true};
    f.outlet.set_presentation_delay(120ms);
    f.outlet.set_audio_slot_source(
        [](aa::core::Nanoseconds) { return std::optional<std::chrono::nanoseconds>{}; });
    std::uint64_t phone = 50'000'000;
    for (int n = 0; n < 60; ++n) {
        ASSERT_NO_FATAL_FAILURE(f.frame(phone));
        phone += 33'000;
        ASSERT_NO_FATAL_FAILURE(f.advance(33));
    }
    ASSERT_NO_FATAL_FAILURE(f.advance(297));
    for (int n = 0; n < 10; ++n) {
        ASSERT_NO_FATAL_FAILURE(f.frame(phone));
        phone += 33'000;
    }
    ASSERT_NO_FATAL_FAILURE(f.advance(300));
    EXPECT_EQ(f.released.size(), 70U);
    EXPECT_EQ(f.outlet.missed_slots(), 6U);
}

enum class VideoReplay {
    fresh_key, no_fresh_key, idle, clock_step, wifi_burst, ambiguous, held_expiry, pending_expiry,
    short_hold, mapped_held_expiry, mapped_pending_expiry, ambiguous_untimed_key, untimed_key_opens
};

class LateVideoReplay : public testing::TestWithParam<VideoReplay> {};

TEST_P(LateVideoReplay, DecodesOnlyAdmittedPicturesAndPreservesCreditsAndPcm) {
    using namespace std::chrono_literals;
    const auto scenario = GetParam();
    const auto fixture = aatestreceiver::parse_annexb_units(
        aa::videotest::load_media_fixture("h264_720p30_baseline_90f.h264"));
    ASSERT_EQ(fixture.size(), 90U);
    ASSERT_TRUE(fixture[0].idr);
    ASSERT_TRUE(aa::wired_receiver::carries_decoder_start(fixture[0].data, p::VideoCodec::h264));
    ASSERT_FALSE(fixture[1].idr);

    aa::session::test::MapTrustStore trust;
    const aa::trust::PhoneIdentity phone{"late-video-replay"};
    trust.set(phone, aa::trust::Decision::approved);
    aa::session::test::ManualClock clock;
    wiredtest::CaptureSink capture;
    aa::diagnostics::Diagnostics diagnostics{capture};
    wiredtest::ScriptedTransport transport;
    wiredtest::RecordingSink audio;
    std::vector<std::string> logs;
    VideoOutlet outlet{[&](const std::string& line) { logs.push_back(line); }};
    outlet.set_phone_pacing(true);
    outlet.set_presentation_delay_source([](aa::core::Nanoseconds) { return 120ms; });
    auto pair = videotest::make_pair({});
    ASSERT_TRUE(pair);
    bool socket_blocked = false;
    std::size_t blocked_sends = 0;
    pair.value().producer.set_datagram_send_for_test(
        [&](int fd, const void* buf, std::size_t len, int flags, int& out_errno) -> std::ptrdiff_t {
            if (socket_blocked) {
                ++blocked_sends;
                out_errno = EAGAIN;
                return -1;
            }
            const auto sent = ::send(fd, buf, len, flags);
            out_errno = sent < 0 ? errno : 0;
            return sent;
        });
    outlet.install(std::move(pair.value().producer));
    aa::app::WiredSessionConfig config;
    config.lifecycle.link = aa::session::LinkKind::wireless;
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
    ASSERT_NO_FATAL_FAILURE(receive(99, p::encode(p::AvSinkSetup{p::AvSinkCodec::h264}).value()));
    ASSERT_NO_FATAL_FAILURE(receive(99, p::encode(p::AvSinkStart{-7, 0}).value()));
    ASSERT_NO_FATAL_FAILURE(receive(100, p::encode(p::AvSinkSetup{p::AvSinkCodec::pcm}).value()));
    ASSERT_NO_FATAL_FAILURE(receive(100, p::encode(p::AvSinkStart{8, 0}).value()));
    ASSERT_TRUE(session.apply(aa::session::Event::negotiation_succeeded));

    std::vector<std::uint64_t> decoded;
    aa::consumer::DecodeConfig decode_config{};
    decode_config.caps = {1280, 720, 30};
    decode_config.backend = aa::consumer::DecodeBackend::software;
    decode_config.on_frame = [&](const aa::consumer::DecodedFrame& frame) { decoded.push_back(frame.frame); };
    auto decoder = aa::consumer::DecodeHelper::open(std::move(decode_config));
    ASSERT_TRUE(decoder);
    struct Delivery {
        std::int64_t content_ns;
        std::int64_t release_ns;
        std::uint64_t frame;
        bool key;
    };
    std::vector<Delivery> delivered;
    const auto drain = [&] {
        for (;;) {
            const auto status = pair.value().consumer.receive(Milliseconds{0});
            if (!status) {
                ASSERT_EQ(status.error().code(), aa::ErrorCode::timeout);
                break;
            }
            if (status.value() != aa::ipc::ReceiveStatus::complete) { continue; }
            const auto& unit = pair.value().consumer.access_unit();
            delivered.push_back({static_cast<std::int64_t>(unit.timestamp_ns), clock.now().count, unit.frame, unit.idr});
            ASSERT_TRUE(decoder.value().submit(unit));
        }
    };

    constexpr std::int64_t start_ms = 10'000;
    constexpr std::int64_t spacing_ms = 33;
    constexpr std::int64_t phone_base_us = 50'000'000;
    constexpr std::int64_t kUntimed = INT64_MIN; // carries no phone time
    const auto data = [&](std::uint8_t channel, std::int32_t session_id, std::int64_t phone_ms,
                          std::span<const std::byte> body) {
        std::vector<std::byte> payload(10);
        const auto phone_us = phone_ms == kUntimed ? 0U
                                                   : static_cast<std::uint64_t>(phone_base_us + phone_ms * 1'000);
        for (unsigned i = 0; i < 8; ++i) {
            payload[9 - i] = static_cast<std::byte>((phone_us >> (i * 8)) & 0xffU);
        }
        payload.insert(payload.end(), body.begin(), body.end());
        const auto before = transport.sent_count();
        ASSERT_NO_FATAL_FAILURE(receive(channel, std::move(payload)));
        ASSERT_EQ(transport.sent_count(), before + 1);
        const auto ack = tr::decode_frame(transport.last_sent());
        ASSERT_TRUE(ack);
        EXPECT_EQ(ack.value().header.channel, channel);
        const auto opened = cipher->open(ack.value().payload);
        ASSERT_TRUE(opened);
        EXPECT_EQ(opened.value(), p::encode_av_sink_ack(session_id).value());
    };

    std::int64_t now_ms = start_ms;
    std::vector<std::vector<std::byte>> expected_pcm;
    const auto advance_to = [&](std::int64_t ms, bool service_video = true) {
        for (; now_ms <= ms; ++now_ms) {
            clock.set({now_ms * kMs});
            if ((now_ms - start_ms) % spacing_ms == 0) {
                // One chunk of 48 kHz, stereo, 16-bit PCM per source interval.
                auto& pcm = expected_pcm.emplace_back(33 * 48 * 4);
                for (std::size_t i = 0; i < pcm.size(); ++i) {
                    pcm[i] = static_cast<std::byte>((expected_pcm.size() + i) & 0xffU);
                }
                ASSERT_NO_FATAL_FAILURE(data(100, 8, now_ms - start_ms, pcm));
            }
            if (service_video) {
                ASSERT_TRUE(outlet.service_pending());
                ASSERT_NO_FATAL_FAILURE(drain());
            }
        }
    };
    std::uint64_t ingress = 0;
    const auto video = [&](std::int64_t phone_ms, std::size_t unit) {
        ++ingress;
        ASSERT_NO_FATAL_FAILURE(data(99, -7, phone_ms, std::as_bytes(std::span{fixture[unit].data})));
        ASSERT_NO_FATAL_FAILURE(drain());
    };

    for (std::size_t i = 0; i < 10; ++i) {
        const auto ms = static_cast<std::int64_t>(i) * spacing_ms;
        ASSERT_NO_FATAL_FAILURE(advance_to(start_ms + ms));
        ASSERT_NO_FATAL_FAILURE(video(ms, i));
    }

    const auto request_sent = p::encode(p::VideoFocusNotification{p::VideoFocusMode::projected, true}).value();
    const auto requests_before = transport.sent_count();
    // The mapped cases keep the pre-stall clock without a re-anchor: an
    // expiry at dispatch (from the hold or a socket retry) of an on-time key,
    // and a 500 ms video-only hold whose oldest frames reach the outlet past
    // their audio (#411 review: the cutoff is not gated on a recovery state).
    const bool mapped_expiry = scenario == VideoReplay::mapped_held_expiry ||
                               scenario == VideoReplay::mapped_pending_expiry;
    const bool short_hold = scenario == VideoReplay::short_hold;
    const bool expire_held = scenario == VideoReplay::held_expiry || scenario == VideoReplay::mapped_held_expiry;
    const bool expire_pending = scenario == VideoReplay::pending_expiry ||
                                scenario == VideoReplay::mapped_pending_expiry;
    const bool long_burst = scenario == VideoReplay::fresh_key || scenario == VideoReplay::no_fresh_key ||
                            scenario == VideoReplay::held_expiry || scenario == VideoReplay::pending_expiry;
    const bool ambiguous = scenario == VideoReplay::ambiguous || scenario == VideoReplay::ambiguous_untimed_key ||
                           scenario == VideoReplay::untimed_key_opens;
    std::optional<std::int64_t> first_content_ms;
    std::optional<std::uint64_t> recovery_frame;
    if (long_burst || mapped_expiry || short_hold) {
        std::size_t next = 10; // the phone frame index after the stall's
        const auto resume = 10 * spacing_ms + (long_burst ? 2050 : 500);
        if (long_burst) {
            ASSERT_NO_FATAL_FAILURE(advance_to(start_ms + resume));
            ASSERT_EQ(delivered.size(), 10U);
            for (std::size_t i = 10; i < 72; ++i) {
                // A complete stale key at 40 is followed by a real reference chain.
                ASSERT_NO_FATAL_FAILURE(video(static_cast<std::int64_t>(i) * spacing_ms, i < 40 ? i : i - 40));
            }
            next = 72;
        } else if (short_hold) {
            ASSERT_NO_FATAL_FAILURE(advance_to(start_ms + resume));
            ASSERT_EQ(delivered.size(), 10U);
            // The held frames (330 .. 825 ms) arrive together, then on time:
            // 10 .. 19 are past their audio's slot + 80 ms, the rest depend on them.
            for (; next < 30; ++next) {
                const auto ms = static_cast<std::int64_t>(next) * spacing_ms;
                if (ms > resume) { ASSERT_NO_FATAL_FAILURE(advance_to(start_ms + ms)); }
                ASSERT_NO_FATAL_FAILURE(video(ms, next));
            }
            ASSERT_NO_FATAL_FAILURE(advance_to(start_ms + 30 * spacing_ms));
            EXPECT_EQ(outlet.idr_snapshot().total_requests, 1U);
            EXPECT_EQ(delivered.size(), 10U);
        }
        if (scenario == VideoReplay::fresh_key || short_hold) {
            first_content_ms = static_cast<std::int64_t>(next) * spacing_ms;
            recovery_frame = ingress + 1;
            ASSERT_NO_FATAL_FAILURE(video(*first_content_ms, 0));
        } else if (expire_held || expire_pending) {
            const auto key_ms = static_cast<std::int64_t>(next) * spacing_ms;
            if (mapped_expiry) { ASSERT_NO_FATAL_FAILURE(advance_to(start_ms + key_ms)); }
            ASSERT_NO_FATAL_FAILURE(video(key_ms, 0));
            // The frames before an on-time key leave before the socket blocks.
            if (mapped_expiry) { ASSERT_NO_FATAL_FAILURE(advance_to(start_ms + key_ms + 100)); }
            socket_blocked = expire_pending;
            // Retire the dependent tail before pausing at the recovery key's slot.
            ASSERT_NO_FATAL_FAILURE(advance_to(start_ms + key_ms + 119));
            // Release 31 ms after the audio slot, once, into a blocked socket.
            // At expiry the pending AU is only 50 ms old, inside its 67 ms
            // socket hold, so the generic queue age limit cannot save this case.
            ASSERT_NO_FATAL_FAILURE(advance_to(start_ms + key_ms + 150, false));
            if (expire_pending) {
                ASSERT_NO_FATAL_FAILURE(advance_to(start_ms + key_ms + 151));
                ASSERT_EQ(outlet.pending_units(), 1U);
                ASSERT_GT(blocked_sends, 0U);
            } else {
                ASSERT_EQ(outlet.delayed_units(), 1U);
            }
            EXPECT_EQ(outlet.idr_snapshot().total_requests, 0U);
            // Let the key become expired before the next release/socket retry.
            ASSERT_NO_FATAL_FAILURE(advance_to(start_ms + key_ms + 200, false));
            socket_blocked = false;
            ASSERT_NO_FATAL_FAILURE(advance_to(start_ms + key_ms + 201));
            EXPECT_EQ(outlet.idr_snapshot().total_requests, 1U);
            EXPECT_EQ(delivered.size(), 10U);
            first_content_ms = static_cast<std::int64_t>(next + 7) * spacing_ms;
            ASSERT_NO_FATAL_FAILURE(advance_to(start_ms + *first_content_ms));
            recovery_frame = ingress + 1;
            ASSERT_NO_FATAL_FAILURE(video(*first_content_ms, 0));
        } else {
            ASSERT_NO_FATAL_FAILURE(video(72 * spacing_ms, 32)); // Fresh delta still needs the skipped chain.
            ASSERT_NO_FATAL_FAILURE(advance_to(start_ms + 73 * spacing_ms));
            ++ingress;
            ASSERT_NO_FATAL_FAILURE(data(99, -7, 73 * spacing_ms, wiredtest::kVideoIdr)); // Bare key.
            ASSERT_NO_FATAL_FAILURE(advance_to(start_ms + resume + 79));
            EXPECT_EQ(outlet.idr_snapshot().total_requests, 0U);
            ASSERT_NO_FATAL_FAILURE(advance_to(start_ms + resume + 80));
            EXPECT_EQ(outlet.idr_snapshot().total_requests, 1U);
            EXPECT_EQ(delivered.size(), 10U);
            first_content_ms = 75 * spacing_ms;
            ASSERT_NO_FATAL_FAILURE(advance_to(start_ms + *first_content_ms));
            recovery_frame = ingress + 1;
            ASSERT_NO_FATAL_FAILURE(video(*first_content_ms, 0));
        }
        for (std::size_t i = 1; i <= 4; ++i) {
            const auto ms = *first_content_ms + static_cast<std::int64_t>(i) * spacing_ms;
            ASSERT_NO_FATAL_FAILURE(advance_to(start_ms + ms));
            ASSERT_NO_FATAL_FAILURE(video(ms, i));
        }
        ASSERT_NO_FATAL_FAILURE(advance_to(start_ms + *first_content_ms + 1'400));
        ASSERT_EQ(delivered.size(), 15U);
        EXPECT_TRUE(delivered[10].key);
        EXPECT_EQ(delivered[10].frame, *recovery_frame);
        EXPECT_EQ(delivered[10].release_ns, (start_ms + *first_content_ms + 120) * kMs);
        for (std::size_t i = 10; i < delivered.size(); ++i) {
            EXPECT_EQ(delivered[i].content_ns, (start_ms + *first_content_ms +
                static_cast<std::int64_t>(i - 10) * spacing_ms) * kMs);
        }
        EXPECT_EQ(outlet.pacing_stats()->resets, 0U);
    } else {
        const auto resume = scenario == VideoReplay::idle ? 4'530 :
                            ambiguous ? 2'380 :
                            scenario == VideoReplay::wifi_burst ? 429 : 330;
        ASSERT_NO_FATAL_FAILURE(advance_to(start_ms + resume));
        if (scenario == VideoReplay::ambiguous) {
            ASSERT_NO_FATAL_FAILURE(video(330, 10));
            // A repeated timestamp cannot corroborate backlog, but a
            // self-configuring key ends recovery whatever its timing (#411
            // review): it starts a new mapping at its arrival, no IDR request.
            ASSERT_NO_FATAL_FAILURE(video(330, 0));
            ASSERT_NO_FATAL_FAILURE(advance_to(start_ms + resume + 79));
            EXPECT_EQ(delivered.size(), 10U);
            ASSERT_NO_FATAL_FAILURE(advance_to(start_ms + resume + 80));
            EXPECT_EQ(outlet.idr_snapshot().total_requests, 0U);
            ASSERT_NO_FATAL_FAILURE(video(363, 0));
            ASSERT_NO_FATAL_FAILURE(advance_to(start_ms + resume + 113));
            ASSERT_NO_FATAL_FAILURE(video(396, 1));
        } else if (scenario == VideoReplay::untimed_key_opens) {
            // The first AU after the stall is an SPS/PPS/IDR without a phone
            // time, then untimed dependants (#411 review). The AU that opens
            // recovery is decided like any other: a self-configuring key
            // relocks at its arrival, so nothing waits on an IDR request.
            ASSERT_NO_FATAL_FAILURE(video(kUntimed, 0));
            for (std::size_t i = 1; i <= 3; ++i) {
                ASSERT_NO_FATAL_FAILURE(advance_to(start_ms + resume + static_cast<std::int64_t>(i) * spacing_ms));
                ASSERT_NO_FATAL_FAILURE(video(kUntimed, i));
            }
        } else if (scenario == VideoReplay::ambiguous_untimed_key) {
            // The window ends without corroboration; the requested key and the
            // frames after it carry no phone time (#411 review). They are shown
            // at their arrivals; freshness is mapped again only once two
            // advancing, comparable timestamps come.
            ASSERT_NO_FATAL_FAILURE(video(330, 10));
            ASSERT_NO_FATAL_FAILURE(advance_to(start_ms + resume + 80));
            EXPECT_EQ(outlet.idr_snapshot().total_requests, 1U);
            ASSERT_NO_FATAL_FAILURE(advance_to(start_ms + resume + 100));
            ASSERT_NO_FATAL_FAILURE(video(kUntimed, 0));
            for (std::size_t i = 1; i <= 4; ++i) {
                ASSERT_NO_FATAL_FAILURE(advance_to(start_ms + resume + 100 + static_cast<std::int64_t>(i) * spacing_ms));
                ASSERT_NO_FATAL_FAILURE(video(i <= 2 ? kUntimed : resume + 100 + static_cast<std::int64_t>(i) * spacing_ms, i));
            }
        } else {
            for (std::size_t i = 0; i < 4; ++i) {
                const auto step = static_cast<std::int64_t>(i) * spacing_ms;
                if (scenario != VideoReplay::wifi_burst) {
                    ASSERT_NO_FATAL_FAILURE(advance_to(start_ms + resume + step));
                }
                const auto pts = scenario == VideoReplay::idle ? resume : scenario == VideoReplay::clock_step ? 780 : 330;
                ASSERT_NO_FATAL_FAILURE(video(pts + step, scenario == VideoReplay::idle ? i : 10 + i));
            }
        }
        ASSERT_NO_FATAL_FAILURE(advance_to(start_ms + resume + 1'400));
        EXPECT_EQ(delivered.size(), scenario == VideoReplay::ambiguous ? 13U :
                                    scenario == VideoReplay::ambiguous_untimed_key ? 15U : 14U);
        if (scenario == VideoReplay::untimed_key_opens) {
            ASSERT_GT(delivered.size(), 10U);
            EXPECT_TRUE(delivered[10].key);
        }
        EXPECT_EQ(outlet.pacing_stats()->resets, scenario == VideoReplay::wifi_burst ? 0U : 1U);
    }

    ASSERT_TRUE(decoder.value().end_of_stream());
    for (int i = 0; i < 100 && decoded.size() < delivered.size(); ++i) {
        ASSERT_TRUE(decoder.value().pump(Milliseconds{20}));
    }
    std::vector<std::uint64_t> expected_paints;
    for (const auto& unit : delivered) { expected_paints.push_back(unit.frame); }
    EXPECT_EQ(decoded, expected_paints);
    EXPECT_EQ(ingress, outlet.ingress_units());
    EXPECT_EQ(audio.payloads, expected_pcm);
    ASSERT_EQ(audio.headers.size(), expected_pcm.size());
    for (std::size_t i = 0; i < audio.headers.size(); ++i) {
        const auto ms = static_cast<std::int64_t>(i) * spacing_ms;
        EXPECT_EQ(audio.headers[i].timestamp.count, (start_ms + ms) * kMs);
        EXPECT_EQ(audio.headers[i].peer_timestamp_us, static_cast<std::uint64_t>(phone_base_us + ms * 1'000));
    }
    std::uint64_t requests = 0;
    for (std::size_t i = requests_before; i < transport.sent_frames().size(); ++i) {
        const auto reply = tr::decode_frame(transport.sent_frames()[i]);
        ASSERT_TRUE(reply);
        if (reply.value().header.channel == 99 && cipher->open(reply.value().payload).value() == request_sent) {
            ++requests;
        }
    }
    const auto expected_requests = scenario == VideoReplay::no_fresh_key || short_hold ||
        scenario == VideoReplay::ambiguous_untimed_key || expire_held || expire_pending ? 1U : 0U;
    EXPECT_EQ(requests, expected_requests);
    EXPECT_EQ(outlet.idr_snapshot().total_requests, expected_requests);
    EXPECT_EQ(outlet.idr_snapshot().episode_requests, 0U);
    for (const auto* freshness : {"null", "\"mapped\""}) {
        const auto record = std::string{"{\"event\":\"video_freshness\",\"freshness\":"} + freshness + "}";
        // Only untimed AUs follow: freshness stays unknown.
        const bool mapped_again = scenario != VideoReplay::untimed_key_opens || freshness[0] == 'n';
        EXPECT_EQ(std::count(logs.begin(), logs.end(), record), (long_burst || ambiguous) && mapped_again ? 1 : 0);
    }
}

INSTANTIATE_TEST_SUITE_P(StallReplay, LateVideoReplay,
    testing::Values(VideoReplay::fresh_key, VideoReplay::no_fresh_key, VideoReplay::idle,
                    VideoReplay::clock_step, VideoReplay::wifi_burst, VideoReplay::ambiguous,
                    VideoReplay::held_expiry, VideoReplay::pending_expiry, VideoReplay::short_hold,
                    VideoReplay::mapped_held_expiry, VideoReplay::mapped_pending_expiry,
                    VideoReplay::ambiguous_untimed_key, VideoReplay::untimed_key_opens),
    ([](const testing::TestParamInfo<VideoReplay>& param) {
        constexpr std::array names{"FreshKey", "NoFreshKey", "Idle", "ClockStep", "WifiBurst", "Ambiguous",
                                   "HeldExpiry", "PendingExpiry", "ShortHold", "MappedHeldExpiry",
                                   "MappedPendingExpiry", "AmbiguousUntimedKey", "UntimedKeyOpens"};
        return names.at(static_cast<std::size_t>(param.param));
    }));

// #256 review: av_role_offset_ms is the audio mapping minus the mean (stamp -
// phone time) of the frames released since the record before, and "null" for
// an interval in which either mapping restarted or had too little data.
TEST(WiredReceiver, VideoSentReportsTheRoleOffsetOfTheStampsAndNullAcrossARestart) {
    using namespace std::chrono_literals;
    PacedOutlet f{true};
    f.outlet.set_presentation_delay(50ms);
    std::optional<std::uint64_t> audio;
    std::size_t asked = 0;
    f.outlet.set_audio_mapping_source([&] { ++asked; return audio; });
    std::vector<std::string> records;
    const auto field = [&] {
        records.clear();
        for (const auto& line : f.media) {
            if (const auto at = line.find(",\"av_role_offset_ms\":"); at != std::string::npos) {
                records.push_back(line.substr(at + 21, line.size() - at - 22));
            }
        }
        return records.empty() ? std::string{"absent"} : records.back();
    };
    std::uint64_t phone = 50'000'000;
    std::size_t from = 0;
    const auto run = [&](int frames, std::uint64_t step_us = 33'000) {
        from = f.media.size();
        for (int n = 0; n < frames; ++n) {
            f.frame(phone);
            f.advance(33);
            phone += step_us;
        }
    };
    // Only the records of the last run.
    const auto since = [&] {
        std::vector<std::string> out;
        for (std::size_t i = from; i < f.media.size(); ++i) {
            if (const auto at = f.media[i].find(",\"av_role_offset_ms\":"); at != std::string::npos) {
                out.push_back(f.media[i].substr(at + 21, f.media[i].size() - at - 22));
            }
        }
        return out;
    };
    ASSERT_NO_FATAL_FAILURE(run(2));
    ASSERT_FALSE(f.released.empty());
    // Every frame arrives on time: its stamp is its arrival.
    const auto video = static_cast<std::uint64_t>(f.released.front().first) - 50'000'000ULL * 1'000;
    audio = video + 80'000'000;
    ASSERT_NO_FATAL_FAILURE(run(120));
    EXPECT_EQ(field(), "80");
    EXPECT_EQ(records.front(), "null"); // the first interval starts the mapping
    EXPECT_EQ(asked, records.size()); // every record starts the audio's next interval too
    audio.reset();
    ASSERT_NO_FATAL_FAILURE(run(60));
    EXPECT_EQ(field(), "null");
    audio = video + 80'000'000;
    ASSERT_NO_FATAL_FAILURE(run(60));
    EXPECT_EQ(field(), "80");
    // Each restart of the video mapping withholds the interval it falls in and
    // no other: a new generation, a missing, a repeated and a backward phone time.
    // Last, a step of 2^60 us (2^63 ns modulo 2^64: two of them overflow a sum),
    // which the phone then keeps.
    for (const auto restart : {0, 1, 2, 3, 4}) {
        ASSERT_NO_FATAL_FAILURE(run(45));
        if (restart == 0) { f.generation = *f.generation + 1; }
        if (restart == 1) { ASSERT_NO_FATAL_FAILURE(f.frame(0)); }
        if (restart == 2) { ASSERT_NO_FATAL_FAILURE(f.frame(phone - 33'000)); }
        if (restart == 3) { ASSERT_NO_FATAL_FAILURE(f.frame(phone - 500'000)); }
        if (restart == 4) {
            phone += std::uint64_t{1} << 60;
            audio = *audio - (std::uint64_t{1} << 60) * 1'000;
            ASSERT_NO_FATAL_FAILURE(f.frame(phone));
        }
        ASSERT_NO_FATAL_FAILURE(f.advance(33));
        phone += 33'000; // the frames after it keep the phone's cadence
        ASSERT_NO_FATAL_FAILURE(run(90));
        const auto after = since();
        ASSERT_GE(after.size(), 2U) << restart;
        EXPECT_EQ(after.front(), "null") << restart;
        // The restarted mapping keeps the stamps on their arrivals here.
        EXPECT_EQ(after.back(), "80") << restart;
        EXPECT_GE(f.outlet.pacing_stats()->resets, static_cast<std::uint64_t>(restart) + 1) << restart;
    }
    // The frame that restarted the mapping is dropped from the hold with the
    // consumer, and the new mapping is only 2 ms from the old one.
    ASSERT_NO_FATAL_FAILURE(run(45));
    ASSERT_NO_FATAL_FAILURE(f.frame(phone));
    ASSERT_NO_FATAL_FAILURE(f.frame(phone - 2'000));
    phone += 33'000;
    auto replacement = videotest::make_pair({});
    ASSERT_TRUE(replacement);
    f.pair.emplace(std::move(replacement.value()));
    f.outlet.install(std::move(f.pair->producer));
    ASSERT_NO_FATAL_FAILURE(f.advance(33));
    ASSERT_NO_FATAL_FAILURE(run(90));
    const auto dropped = since();
    ASSERT_GE(dropped.size(), 2U);
    EXPECT_EQ(dropped.front(), "null");
    EXPECT_EQ(dropped.back(), "80");
    // reset(): the next interval is withheld.
    f.outlet.reset();
    ASSERT_NO_FATAL_FAILURE(run(90));
    const auto after = since();
    ASSERT_GE(after.size(), 2U);
    EXPECT_EQ(after.front(), "null");
    EXPECT_EQ(after.back(), "80");
    EXPECT_EQ(f.outlet.role_offset_ms(), "80");
}

TEST(WiredReceiver, RoleOffsetWaitsForBothRolesAfterSubTwoSecondVideoClockSteps) {
    using namespace std::chrono_literals;
    struct Step {
        std::int64_t phone_ms;
        std::int64_t gap_ms;
    };
    for (const auto [step, gap] : {Step{51, 0}, Step{80, 0}, Step{80, 170}, Step{80, 4'200},
                                  Step{-51, 0}, Step{-80, 0}, Step{-80, 35}, Step{-80, 47},
                                  Step{-80, 4'200}, Step{-350, 0},
                                  Step{-100, 170}, Step{-350, 500}}) {
        SCOPED_TRACE(::testing::Message{} << "step " << step << " ms, gap " << gap << " ms");
        PacedOutlet f{true};
        // A hold that keeps the stepped frames (up to 383 ms past the old
        // mapping) inside the #259 freshness cutoff: these frames carry no
        // key, so a cutoff drop would freeze video for the rest of the test.
        f.outlet.set_presentation_delay(350ms);
        std::uint64_t phone = 50'000'000;
        const auto original_audio = static_cast<std::uint64_t>(f.ns()) - phone * 1'000 + 80'000'000;
        std::optional<std::uint64_t> audio{original_audio};
        f.outlet.set_audio_mapping_source([&] { return audio; });
        const auto run = [&](int frames) {
            for (int n = 0; n < frames; ++n) {
                ASSERT_NO_FATAL_FAILURE(f.frame(phone));
                ASSERT_NO_FATAL_FAILURE(f.advance(33));
                phone += 33'000;
            }
        };
        ASSERT_NO_FATAL_FAILURE(run(65));
        ASSERT_EQ(f.outlet.role_offset_ms(), "80");

        ASSERT_NO_FATAL_FAILURE(f.advance(gap));
        phone += static_cast<std::uint64_t>((step + gap) * 1'000);
        const auto before = f.outlet.role_offset_report().first;
        ASSERT_NO_FATAL_FAILURE(f.frame(phone));
        EXPECT_EQ(f.outlet.role_offset_ms(), "null"); // ingress, before the step frame dispatches
        EXPECT_EQ(f.outlet.role_offset_report().first, before);
        const bool restarts_on_ingress = 33 + gap + step <= 0
                                      || gap * kMs >= aa::core::LeastWindow::kWindowNs;
        EXPECT_EQ(f.outlet.pacing_stats()->resets, restarts_on_ingress ? 1U : 0U);
        ASSERT_NO_FATAL_FAILURE(f.advance(33));
        phone += 33'000;
        // Even a stable new video epoch cannot use audio still on the old basis.
        auto last_report = before;
        for (int n = 0; n < 120; ++n) {
            ASSERT_NO_FATAL_FAILURE(run(1));
            const auto [count, offset] = f.outlet.role_offset_report();
            if (count != last_report) {
                EXPECT_EQ(offset, "null");
                last_report = count;
            }
        }
        EXPECT_GE(last_report, before + 3);
        EXPECT_EQ(f.outlet.pacing_stats()->resets, 1U);
        audio.reset();
        ASSERT_NO_FATAL_FAILURE(run(60));
        EXPECT_EQ(f.outlet.role_offset_ms(), "null");
        audio = original_audio - static_cast<std::uint64_t>(step * kMs);
        ASSERT_NO_FATAL_FAILURE(run(60));
        EXPECT_EQ(f.outlet.role_offset_ms(), "80");
    }
}

TEST(WiredReceiver, RoleOffsetPreservesAValidIntervalBeforeTheFirstReport) {
    using namespace std::chrono_literals;
    PacedOutlet f{true};
    f.outlet.set_presentation_delay(120ms);
    std::uint64_t phone = 50'000'000;
    auto audio = static_cast<std::uint64_t>(f.ns()) - phone * 1'000 + 80'000'000;
    int peeks = 0;
    f.outlet.set_audio_mapping_source([&] { return audio; }, [&] { ++peeks; return audio; });
    const auto run = [&](int count) {
        for (int i = 0; i < count; ++i) {
            ASSERT_NO_FATAL_FAILURE(f.frame(phone));
            ASSERT_NO_FATAL_FAILURE(f.advance(33));
            phone += 33'000;
        }
    };
    ASSERT_NO_FATAL_FAILURE(run(22));
    ASSERT_EQ(f.outlet.role_offset_ms(), "null");
    phone += 80'000;
    ASSERT_NO_FATAL_FAILURE(run(90));
    EXPECT_EQ(peeks, 1);
    EXPECT_EQ(f.outlet.pacing_stats()->resets, 1U);
    EXPECT_EQ(f.outlet.role_offset_ms(), "null"); // video alone stepped
    audio -= 80'000'000;
    ASSERT_NO_FATAL_FAILURE(run(60));
    EXPECT_EQ(f.outlet.role_offset_ms(), "80");
}

// #186: the first audio write is in flight at 4 s. There is no valid
// audio interval yet. These observations have two possible explanations:
//   * the video path lost 80 ms of delay, so the new basis is +80 ms;
//   * only the phone's video clock advanced 80 ms, so the same +80 ms
//     calculation is spurious (equal timestamps no longer pair content).
// Neither the first valid audio interval nor more steady samples distinguish
// them. Only the new stream below establishes a fresh comparison.
TEST(WiredReceiver, RoleOffsetCannotInferAFirstBasisAcrossAFourSecondClockStep) {
    using namespace std::chrono_literals;
    PacedOutlet f{true};
    f.outlet.set_presentation_delay(120ms);
    std::uint64_t phone = 50'000'000;
    const auto audio_stamp = static_cast<std::uint64_t>(f.ns()) - phone * 1'000;
    bool started = false;
    std::optional<std::uint64_t> audio;
    f.outlet.set_audio_started_source([&] { return started; });
    f.outlet.set_audio_mapping_source([&] { return audio; }, [&] { return audio; });
    const auto run = [&](int count) {
        for (int i = 0; i < count; ++i) {
            ASSERT_NO_FATAL_FAILURE(f.frame(phone));
            f.now += 33'333us;
            ASSERT_TRUE(f.outlet.release_held());
            f.drain();
            phone += 33'333;
        }
    };
    ASSERT_NO_FATAL_FAILURE(run(120));
    ASSERT_EQ(f.outlet.pacing_stats()->resets, 0U);
    ASSERT_EQ(f.outlet.role_offset_ms(), "null");
    started = true;
    phone += 80'000;
    ASSERT_NO_FATAL_FAILURE(run(4));
    ASSERT_EQ(f.outlet.pacing_stats()->resets, 1U);
    audio = audio_stamp;
    const auto reports = f.outlet.role_offset_report().first;
    for (int second = 0; second < 5; ++second) {
        ASSERT_NO_FATAL_FAILURE(run(30));
        EXPECT_EQ(f.outlet.role_offset_ms(), "null");
    }
    EXPECT_GE(f.outlet.role_offset_report().first, reports + 5);
    const auto missing_basis = [](const std::string& line) {
        return line.find(R"("av_role_offset_blocked":"no_prior_basis")") != std::string::npos;
    };
    EXPECT_GE(std::count_if(f.media.begin(), f.media.end(), missing_basis), 5);
    f.media.clear();
    f.generation = 2;
    ASSERT_NO_FATAL_FAILURE(run(120));
    EXPECT_EQ(f.outlet.role_offset_ms(), "80");
    EXPECT_TRUE(std::none_of(f.media.begin(), f.media.end(), missing_basis));
}

// #186: a stream can open with a late burst, and the frames that then arrive on
// time restart the video clock. Before any audio that restart has no offset to
// protect, so the first audio establishes one. The live run withheld it for the
// whole session. Once audio plays the fence of #410 stays, also while its first
// interval has no mapping yet (#473 review) or when nothing says it plays.
TEST(WiredReceiver, RoleOffsetSurvivesAVideoClockRestartBeforeTheFirstAudio) {
    using namespace std::chrono_literals;
    enum class Audio { none, unknown, started, mapped };
    for (const auto at_restart : {Audio::none, Audio::unknown, Audio::started, Audio::mapped}) {
        SCOPED_TRACE(static_cast<int>(at_restart));
        PacedOutlet f{true};
        f.outlet.set_presentation_delay(350ms);
        std::uint64_t phone = 50'000'000;
        const auto on_time = static_cast<std::uint64_t>(f.ns()) - phone * 1'000 + 80'000'000;
        bool started = at_restart == Audio::started || at_restart == Audio::mapped;
        std::optional<std::uint64_t> audio;
        if (at_restart == Audio::mapped) { audio = on_time; }
        f.outlet.set_audio_mapping_source([&] { return audio; });
        if (at_restart != Audio::unknown) { f.outlet.set_audio_started_source([&] { return started; }); }
        const auto run = [&](int frames) {
            for (int n = 0; n < frames; ++n) {
                ASSERT_NO_FATAL_FAILURE(f.frame(phone));
                ASSERT_NO_FATAL_FAILURE(f.advance(33));
                phone += 33'000;
            }
        };
        ASSERT_NO_FATAL_FAILURE(f.advance(80)); // the first frames arrive 80 ms late
        ASSERT_NO_FATAL_FAILURE(run(2));
        phone += 80'000; // and the rest on time
        ASSERT_NO_FATAL_FAILURE(run(120));
        ASSERT_EQ(f.outlet.pacing_stats()->resets, 1U);
        EXPECT_EQ(f.outlet.role_offset_ms(), "null");
        audio = on_time;
        started = true;
        ASSERT_NO_FATAL_FAILURE(run(120));
        EXPECT_EQ(f.outlet.role_offset_ms(), at_restart == Audio::none ? "80" : "null");
    }
}

// #411 review: late-video recovery re-anchors the video clock (a relock at a
// self-configuring key, or the window's timeout). Like any re-anchor it cannot
// publish a numeric role offset until audio corroborates the new basis: after
// 4.2 s of idle video, a resumed key whose phone time stepped back 350 ms was
// reported as -270 ms instead of null.
TEST(WiredReceiver, RoleOffsetWaitsForAudioAfterARecoveryRelock) {
    using namespace std::chrono_literals;
    const std::vector<std::byte> key{std::byte{0}, std::byte{0}, std::byte{0}, std::byte{1}, std::byte{0x67},
                                     std::byte{1}, std::byte{0}, std::byte{0}, std::byte{0}, std::byte{1},
                                     std::byte{0x68}, std::byte{1}, std::byte{0}, std::byte{0}, std::byte{1},
                                     std::byte{0x65}, std::byte{1}};
    for (const auto hold : {50ms, 120ms}) {
        SCOPED_TRACE(hold.count());
        PacedOutlet f{true};
        f.outlet.set_presentation_delay(hold);
        std::uint64_t phone = 50'000'000;
        const auto original_audio = static_cast<std::uint64_t>(f.ns()) - phone * 1'000 + 80'000'000;
        std::optional<std::uint64_t> audio{original_audio};
        f.outlet.set_audio_mapping_source([&] { return audio; });
        const auto run = [&](int frames) {
            for (int n = 0; n < frames; ++n) {
                ASSERT_NO_FATAL_FAILURE(f.frame(phone));
                ASSERT_NO_FATAL_FAILURE(f.advance(33));
                phone += 33'000;
            }
        };
        ASSERT_NO_FATAL_FAILURE(run(65));
        ASSERT_EQ(f.outlet.role_offset_ms(), "80");
        ASSERT_NO_FATAL_FAILURE(f.advance(4'200));
        phone += (4'200 - 350) * 1'000;
        const auto shown = f.released.size();
        const auto before = f.outlet.role_offset_report().first;
        ASSERT_NO_FATAL_FAILURE(f.frame(phone, 0, key));
        ASSERT_NO_FATAL_FAILURE(f.advance(33));
        phone += 33'000;
        auto last_report = before;
        for (int n = 0; n < 120; ++n) {
            ASSERT_NO_FATAL_FAILURE(run(1));
            const auto [count, offset] = f.outlet.role_offset_report();
            if (count != last_report) {
                EXPECT_EQ(offset, "null");
                last_report = count;
            }
        }
        EXPECT_GT(f.released.size(), shown + 100); // the key relocked and video resumed
        EXPECT_GE(last_report, before + 3);
        EXPECT_EQ(f.outlet.idr_snapshot().total_requests, 0U);
        // Audio that moved with the video corroborates the new basis.
        audio = original_audio + 350 * kMs;
        ASSERT_NO_FATAL_FAILURE(run(60));
        EXPECT_EQ(f.outlet.role_offset_ms(), "80");
    }
}

TEST(WiredReceiver, RoleOffsetFollowsASustainedVideoPathDelayWithContinuousPhoneTime) {
    using namespace std::chrono_literals;
    PacedOutlet f{true};
    // Inside the #259 freshness cutoff while the envelope follows the 180 ms
    // delay: these frames carry no key to resume at after a cutoff drop.
    f.outlet.set_presentation_delay(350ms);
    std::uint64_t phone = 50'000'000;
    const auto audio = static_cast<std::uint64_t>(f.ns()) - phone * 1'000 + 80'000'000;
    f.outlet.set_audio_mapping_source([&] { return std::optional{audio}; });
    const auto run = [&](int frames) {
        for (int n = 0; n < frames; ++n) {
            ASSERT_NO_FATAL_FAILURE(f.frame(phone));
            ASSERT_NO_FATAL_FAILURE(f.advance(33));
            phone += 33'000;
        }
    };
    ASSERT_NO_FATAL_FAILURE(run(65));
    ASSERT_EQ(f.outlet.role_offset_ms(), "80");
    ASSERT_NO_FATAL_FAILURE(f.advance(180)); // later arrivals, same phone cadence
    ASSERT_NO_FATAL_FAILURE(run(240));
    EXPECT_EQ(f.outlet.role_offset_ms(), "-100");
    EXPECT_EQ(f.outlet.pacing_stats()->resets, 0U);
}

TEST(WiredReceiver, RoleOffsetFencesHeldAndPendingVideoBeforeTheReportBoundary) {
    using namespace std::chrono_literals;
    for (const bool pending : {false, true}) {
        SCOPED_TRACE(pending);
        PacedOutlet f{true};
        f.outlet.set_presentation_delay(50ms);
        std::uint64_t phone = 50'000'000;
        auto audio = static_cast<std::uint64_t>(f.ns()) - phone * 1'000 + 80'000'000;
        f.outlet.set_audio_mapping_source([&] { return std::optional{audio}; });
        const auto run = [&](int frames) {
            for (int n = 0; n < frames; ++n) {
                ASSERT_NO_FATAL_FAILURE(f.frame(phone));
                ASSERT_NO_FATAL_FAILURE(f.advance(33));
                phone += 33'000;
            }
        };
        ASSERT_NO_FATAL_FAILURE(run(61));
        ASSERT_EQ(f.released.size(), 60U);
        ASSERT_EQ(f.outlet.delayed_units(), 1U);
        const auto [reports, offset] = f.outlet.role_offset_report();
        ASSERT_EQ(offset, "80");
        if (pending) {
            f.blocked = true;
            ASSERT_NO_FATAL_FAILURE(f.advance(17));
            ASSERT_EQ(f.outlet.pending_units(), 1U);
        } else {
            f.now += 17ms; // the pre-step AU is due on the next ingress
        }

        phone += 90'000;
        ASSERT_NO_FATAL_FAILURE(f.frame(phone, 17 * kMs));
        EXPECT_EQ(f.outlet.role_offset_ms(), "null");
        EXPECT_EQ(f.outlet.pacing_stats()->resets, 0U); // still a candidate
        if (pending) {
            // Confirm while the old AU is still in the socket queue.
            ASSERT_NO_FATAL_FAILURE(f.advance(16));
            phone += 33'000;
            ASSERT_NO_FATAL_FAILURE(f.frame(phone));
            ASSERT_NO_FATAL_FAILURE(f.advance(33));
            phone += 33'000;
            ASSERT_NO_FATAL_FAILURE(f.frame(phone));
            ASSERT_EQ(f.outlet.pacing_stats()->resets, 1U);
            ASSERT_EQ(f.outlet.pending_units(), 1U);
            f.blocked = false;
            ASSERT_TRUE(f.outlet.service_pending());
            f.drain();
        }
        ASSERT_EQ(f.released.size(), 61U);
        EXPECT_EQ(f.outlet.role_offset_report(), (std::pair{reports + 1, std::string{"null"}}));
        const auto report = std::find_if(f.media.rbegin(), f.media.rend(), [](const auto& line) {
            return line.find("\"event\":\"video_sent\"") != std::string::npos;
        });
        ASSERT_NE(report, f.media.rend());
        EXPECT_NE(report->find("\"av_role_offset_ms\":null"), std::string::npos);
        ASSERT_NO_FATAL_FAILURE(f.advance(pending ? 33 : 16));
        phone += 33'000;
        audio -= 90'000'000;
        ASSERT_NO_FATAL_FAILURE(run(90));
        EXPECT_EQ(f.outlet.role_offset_ms(), "80");
    }
}

// A restarted stream (generation) and reset() restart the mapping: no phone
// time of the old one is compared with the new one's. The hold cap applies to
// the content time, and its count is unchanged.
TEST(WiredReceiver, PhonePacingRestartsWithTheStreamAndKeepsTheHoldCap) {
    using namespace std::chrono_literals;
    PacedOutlet f{true};
    f.outlet.set_presentation_delay_source([](aa::core::Nanoseconds) { return std::chrono::nanoseconds{600ms}; });
    ASSERT_NO_FATAL_FAILURE(f.frame(50'000'000));
    ASSERT_NO_FATAL_FAILURE(f.advance(100));
    ASSERT_NO_FATAL_FAILURE(f.frame(50'033'000)); // 67 ms late
    EXPECT_EQ(f.outlet.pacing_stats()->lateness_ns, 67 * kMs);
    f.generation = 2;
    ASSERT_NO_FATAL_FAILURE(f.advance(1));
    ASSERT_NO_FATAL_FAILURE(f.frame(50'066'000));
    EXPECT_EQ(f.outlet.pacing_stats()->resets, 1U);
    EXPECT_EQ(f.outlet.pacing_stats()->lateness_ns, 0);
    const auto start = f.ns() - 101 * kMs;
    ASSERT_NO_FATAL_FAILURE(f.advance(500));
    ASSERT_EQ(f.released.size(), 3U);
    EXPECT_EQ(f.released[0].second - start, 400 * kMs); // kMaxPresentationDelay
    EXPECT_EQ(f.released[1].second - start, 433 * kMs);
    EXPECT_EQ(f.released[2].second - start, 501 * kMs);
    EXPECT_EQ(f.outlet.capped_holds(), 3U);
    f.outlet.reset();
    EXPECT_EQ(f.outlet.pacing_stats()->resets, 2U);
}

} // namespace

// #257: no keyframe request while a keyframe of the current stream is held.
namespace {

struct HeldKeyframe final {
    std::chrono::steady_clock::time_point now{std::chrono::seconds{1500}};
    std::size_t nudges{};
    std::size_t transitions{};
    std::size_t fail_next{}; // requests that fail before any reaches the phone
    std::size_t failures{};
    std::vector<std::string> logs{};
    VideoOutlet outlet{[this](const std::string& line) { logs.push_back(line); }};
    std::optional<videotest::Pair> pair{};
    bool blocked{};
    std::uint64_t generation{1};
    std::uint64_t sequence{};
    p::VideoProfile profile{1920, 1080, 60, p::VideoCodec::h265};

    explicit HeldKeyframe(bool consumer = true) {
        VideoOutlet::IdrRecoveryHooks hooks;
        hooks.projecting = [] { return true; };
        hooks.request_idr_with_mode = [this](bool transition) -> aa::core::Result<void> {
            if (fail_next > 0) {
                --fail_next;
                ++failures;
                return aa::Error{aa::ErrorCode::transport_closed};
            }
            ++(transition ? transitions : nudges);
            return {};
        };
        hooks.clock = [this] { return now; };
        outlet.set_idr_recovery(std::move(hooks));
        if (consumer) { install(); }
        outlet.set_presentation_delay(std::chrono::milliseconds{120});
    }
    void install() {
        auto made = videotest::make_pair({});
        if (!made) { std::abort(); }
        made.value().producer.set_datagram_send_for_test(
            [this](int fd, const void* buf, std::size_t len, int flags, int& out_errno) -> std::ptrdiff_t {
                if (blocked) { out_errno = EAGAIN; return -1; }
                const auto sent = ::send(fd, buf, len, flags);
                out_errno = (sent < 0) ? errno : 0;
                return sent;
            });
        outlet.install(std::move(made.value().producer));
        pair.emplace(std::move(made.value()));
    }
    // A keyframe comes with its parameter sets unless `bare`.
    void frame(bool idr, std::size_t bytes = 1024, bool bare = false) {
        const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count();
        p::MessageHeader header{p::ChannelRole::video, ++sequence, aa::core::Nanoseconds{ns}};
        header.video_profile = profile;
        header.video_session = 1;
        header.video_generation = generation;
        auto payload = make_h265_au(idr, bytes, std::byte{0x22});
        if (idr && !bare) {
            for (const unsigned type : {34U, 33U, 32U}) {
                const std::array<std::byte, 7> nal{std::byte{0}, std::byte{0}, std::byte{0}, std::byte{1},
                                                   static_cast<std::byte>(type << 1U), std::byte{1}, std::byte{0x40}};
                payload.insert(payload.begin(), nal.begin(), nal.end());
            }
        }
        ASSERT_TRUE(outlet.on_message({header, payload}));
    }
    void advance(std::int64_t ms, bool service = true) {
        for (std::int64_t n = 0; n < ms; ++n) {
            now += std::chrono::milliseconds{1};
            ASSERT_TRUE(service ? outlet.service_pending() : outlet.release_held());
        }
    }
    [[nodiscard]] std::size_t requests() const { return nudges + transitions; }
};

// A keyframe arrives just before the startup escalation is due (#260): before
// its 120 ms hold ends the next request would be a focus transition.
TEST(WiredReceiver, AHeldKeyframeStopsStartupRequestsAndTheEscalation) {
    for (const bool timer_path : {false, true}) {
        HeldKeyframe f;
        ASSERT_TRUE(f.outlet.request_startup_idr());
        ASSERT_NO_FATAL_FAILURE(f.advance(1'444));
        ASSERT_EQ(f.nudges, 6U);
        ASSERT_NO_FATAL_FAILURE(f.frame(true));
        ASSERT_NO_FATAL_FAILURE(f.frame(false));
        ASSERT_NO_FATAL_FAILURE(f.advance(119)); // past the escalation's time
        EXPECT_EQ(f.outlet.request_idr_external("consumer_ipc").value(), false);
        EXPECT_EQ(f.requests(), 6U);
        EXPECT_EQ(f.outlet.delayed_units(), 2U);
        ASSERT_NO_FATAL_FAILURE(f.advance(1, !timer_path));
        ASSERT_TRUE(receive_complete_au(f.pair->consumer).has_value());
        ASSERT_NO_FATAL_FAILURE(f.advance(2'000));
        EXPECT_EQ(f.nudges, 6U);
        EXPECT_EQ(f.transitions, 0U);
        // The wait still ends at the dispatch: 1444 + 120 ms.
        EXPECT_NE(std::find_if(f.logs.begin(), f.logs.end(), [](const std::string& line) {
            return line.find("\"event\":\"idr_recovered\"") != std::string::npos
                && line.find("1564") != std::string::npos;
        }), f.logs.end());
    }
}

// A keyframe already held when a wait opens ends it: what the consumer lost had
// left before the keyframe will.
TEST(WiredReceiver, AKeyframeHeldBeforeAConsumerLossEndsItsWait) {
    HeldKeyframe f;
    ASSERT_NO_FATAL_FAILURE(f.frame(true));
    EXPECT_EQ(f.outlet.request_idr_external("consumer_ipc").value(), false);
    ASSERT_NO_FATAL_FAILURE(f.advance(120));
    EXPECT_EQ(f.requests(), 0U);
    EXPECT_NE(std::find_if(f.logs.begin(), f.logs.end(), [](const std::string& line) {
        return line.find("\"event\":\"idr_recovered\"") != std::string::npos;
    }), f.logs.end());
    // Once it has left it ends nothing: a later loss is requested.
    EXPECT_EQ(f.outlet.request_idr_external("consumer_ipc").value(), true);
    EXPECT_EQ(f.requests(), 1U);
}

TEST(WiredReceiver, OnlyAHeldKeyframeStopsRequests) {
    HeldKeyframe f;
    ASSERT_TRUE(f.outlet.request_startup_idr());
    for (int n = 0; n < 15; ++n) {
        ASSERT_NO_FATAL_FAILURE(f.frame(false));
        ASSERT_NO_FATAL_FAILURE(f.advance(n < 14 ? 100 : 99));
    }
    EXPECT_EQ(f.nudges, 6U); // #260: no transition in the first 1.5 s of a start
    EXPECT_EQ(f.transitions, 0U);
    ASSERT_NO_FATAL_FAILURE(f.frame(false));
    ASSERT_NO_FATAL_FAILURE(f.advance(1));
    EXPECT_EQ(f.nudges, 6U);
    EXPECT_EQ(f.transitions, 1U);
}

// #204: a startup request that fails is retried by service_pending() alone (no
// frame, no consumer IPC) once its backoff ends, and the failures do not count
// toward the escalation.
TEST(WiredReceiver, AFailedStartupRequestIsRetriedByServicePending) {
    HeldKeyframe f;
    f.fail_next = 2;
    ASSERT_TRUE(f.outlet.request_startup_idr());
    EXPECT_EQ(f.failures, 1U);
    ASSERT_NO_FATAL_FAILURE(f.advance(249));
    EXPECT_EQ(f.failures, 1U); // backoff 250 ms
    ASSERT_NO_FATAL_FAILURE(f.advance(1));
    EXPECT_EQ(f.failures, 2U);
    EXPECT_EQ(f.requests(), 0U);
    ASSERT_NO_FATAL_FAILURE(f.advance(499));
    EXPECT_EQ(f.requests(), 0U); // backoff 500 ms
    ASSERT_NO_FATAL_FAILURE(f.advance(1));
    EXPECT_EQ(f.nudges, 1U);
    ASSERT_NO_FATAL_FAILURE(f.advance(700));
    EXPECT_EQ(f.transitions, 0U); // still inside the start's 1.5 s deferral
    ASSERT_NO_FATAL_FAILURE(f.frame(true));
    ASSERT_NO_FATAL_FAILURE(f.advance(120));
    ASSERT_TRUE(receive_complete_au(f.pair->consumer).has_value());
    const auto sent = f.requests();
    ASSERT_NO_FATAL_FAILURE(f.advance(2'000));
    EXPECT_EQ(f.requests(), sent); // the keyframe ended the wait
    EXPECT_EQ(f.transitions, 0U);
}

// #204: a start with no consumer attached gets its escalation clock at the
// consumer's install(), not at the video start: the first consumer is nudged
// for the start's 1.5 s before any focus transition.
TEST(WiredReceiver, AStartupWaitIsReAnchoredWhenItsFirstConsumerAttaches) {
    HeldKeyframe f{false};
    ASSERT_TRUE(f.outlet.request_startup_idr());
    EXPECT_EQ(f.nudges, 1U); // the phone is asked at video start
    ASSERT_NO_FATAL_FAILURE(f.advance(3'000));
    EXPECT_EQ(f.requests(), 1U); // no consumer: nothing more is asked
    f.install();
    ASSERT_NO_FATAL_FAILURE(f.advance(1'400));
    EXPECT_EQ(f.transitions, 0U);
    EXPECT_GE(f.nudges, 6U);
    ASSERT_NO_FATAL_FAILURE(f.advance(400));
    EXPECT_EQ(f.transitions, 1U);
}

// #396 review: a wait that escalated before any consumer attached (here a
// second start sends the transition) still gives the first consumer its 1.5 s
// of nudges; the transition cooldown is kept.
TEST(WiredReceiver, AnEscalatedStartupWaitIsReAnchoredWhenItsFirstConsumerAttaches) {
    HeldKeyframe f{false};
    ASSERT_TRUE(f.outlet.request_startup_idr());
    ASSERT_NO_FATAL_FAILURE(f.advance(2'000));
    ASSERT_TRUE(f.outlet.request_startup_idr());
    ASSERT_EQ(f.transitions, 1U); // escalated with no consumer
    ASSERT_NO_FATAL_FAILURE(f.advance(6'000)); // past the 5 s transition cooldown
    ASSERT_EQ(f.requests(), 2U);
    f.install();
    ASSERT_NO_FATAL_FAILURE(f.advance(1'400));
    EXPECT_EQ(f.transitions, 1U);
    EXPECT_GE(f.nudges, 6U);
    ASSERT_NO_FATAL_FAILURE(f.advance(400));
    EXPECT_EQ(f.transitions, 2U);
}

// The deferral belongs to its start: a consumer's request in it nudges too, a
// wait already open cannot escalate early in the new stream, and a wait after
// the start's keyframe escalates as before.
TEST(WiredReceiver, StartupEscalationDeferralEndsWithItsStart) {
    {
        HeldKeyframe f;
        ASSERT_NO_FATAL_FAILURE(f.advance(10));
        ASSERT_TRUE(f.outlet.request_idr_external("consumer_ipc").value());
        for (int n = 0; n < 2; ++n) {
            ASSERT_NO_FATAL_FAILURE(f.advance(250));
            ASSERT_TRUE(f.outlet.request_idr_external("consumer_ipc").value());
        }
        ASSERT_EQ(f.nudges, 3U);
        ASSERT_NO_FATAL_FAILURE(f.advance(250));
        ASSERT_TRUE(f.outlet.request_startup_idr());
        EXPECT_NE(std::find(f.logs.begin(), f.logs.end(), "{\"event\":\"video_start\"}"), f.logs.end());
        EXPECT_EQ(f.nudges, 4U); // the old wait's fourth request
        f.now += std::chrono::milliseconds{250}; // unserviced: the consumer asks first
        EXPECT_EQ(f.outlet.request_idr_external("consumer_ipc").value(), true);
        EXPECT_EQ(f.nudges, 5U);
        ASSERT_NO_FATAL_FAILURE(f.advance(1'249));
        EXPECT_EQ(f.transitions, 0U);
        ASSERT_NO_FATAL_FAILURE(f.advance(1));
        EXPECT_EQ(f.transitions, 1U);
    }
    { // starts without a keyframe do not put the escalation off
        HeldKeyframe f;
        ASSERT_TRUE(f.outlet.request_startup_idr());
        ASSERT_NO_FATAL_FAILURE(f.advance(1'000));
        ASSERT_TRUE(f.outlet.request_startup_idr());
        ASSERT_NO_FATAL_FAILURE(f.advance(499));
        EXPECT_EQ(f.transitions, 0U);
        ASSERT_NO_FATAL_FAILURE(f.advance(251));
        EXPECT_EQ(f.transitions, 1U);
    }
    {
        HeldKeyframe f;
        ASSERT_TRUE(f.outlet.request_startup_idr());
        ASSERT_NO_FATAL_FAILURE(f.frame(true));
        ASSERT_NO_FATAL_FAILURE(f.advance(120));
        ASSERT_TRUE(receive_complete_au(f.pair->consumer).has_value());
        ASSERT_NO_FATAL_FAILURE(f.advance(250));
        for (int n = 0; n < 3; ++n) {
            ASSERT_TRUE(f.outlet.request_idr_external("consumer_ipc").value());
            ASSERT_NO_FATAL_FAILURE(f.advance(250));
        }
        EXPECT_EQ(f.nudges, 4U); // the startup nudge and three recovery nudges
        EXPECT_EQ(f.transitions, 0U);
        ASSERT_TRUE(f.outlet.request_idr_external("consumer_ipc").value());
        EXPECT_EQ(f.transitions, 1U);
    }
}

// A keyframe of the stream before, delivered after a new start, neither ends the
// new start's wait nor its escalation deferral: the new encoder may stay silent.
TEST(WiredReceiver, AnOldKeyframeDeliveredAfterANewStartDoesNotEndItsWait) {
    for (const bool was_blocked : {false, true}) {
        SCOPED_TRACE(was_blocked ? "blocked in the send queue" : "in the playout delay");
        HeldKeyframe f;
        ASSERT_NO_FATAL_FAILURE(f.frame(true));
        if (was_blocked) {
            f.blocked = true;
            ASSERT_NO_FATAL_FAILURE(f.advance(120)); // due, and held by the full socket
            ASSERT_EQ(f.outlet.pending_units(), 1U);
        } else {
            ASSERT_NO_FATAL_FAILURE(f.advance(100));
        }
        ASSERT_TRUE(f.outlet.request_startup_idr());
        ASSERT_EQ(f.nudges, 1U);
        f.blocked = false;
        ASSERT_NO_FATAL_FAILURE(f.advance(30));
        ASSERT_TRUE(receive_complete_au(f.pair->consumer).has_value()); // the old keyframe
        EXPECT_TRUE(std::none_of(f.logs.begin(), f.logs.end(), [](const std::string& line) {
            return line.find("\"event\":\"idr_recovered\"") != std::string::npos;
        }));
        ASSERT_NO_FATAL_FAILURE(f.advance(1'469));
        EXPECT_EQ(f.nudges, 6U); // 250 ms apart from the new start on
        EXPECT_EQ(f.transitions, 0U);
        ASSERT_NO_FATAL_FAILURE(f.advance(1));
        EXPECT_EQ(f.transitions, 1U);
    }
}

// A keyframe without its decoder configuration cannot start a consumer that
// attached late, so it stops no request. Every codec.
TEST(WiredReceiver, AHeldKeyframeWithoutDecoderConfigurationDoesNotStopRequests) {
    {
        HeldKeyframe f;
        ASSERT_NO_FATAL_FAILURE(f.frame(true, 1024, true));
        EXPECT_EQ(f.outlet.request_idr_external("consumer_ipc").value(), true);
    }
    using Bytes = std::vector<std::byte>;
    const auto bytes = [](std::initializer_list<unsigned> values) {
        Bytes out;
        for (const auto value : values) { out.push_back(static_cast<std::byte>(value)); }
        return out;
    };
    struct Case final { p::VideoCodec codec; Bytes unit; bool starts; };
    const std::vector<Case> cases{
        {p::VideoCodec::h264, bytes({0,0,0,1,0x67,1,0,0,0,1,0x68,1,0,0,1,0x65,1}), true},
        {p::VideoCodec::h264, bytes({0,0,0,1,0x67,1,0,0,1,0x65,1}), false}, // no PPS
        {p::VideoCodec::h264, bytes({0,0,0,1,0x65,1,0,0,1,0x67,1,0,0,1,0x68,1}), false}, // too late
        {p::VideoCodec::h265, bytes({0,0,1,0x42,1,0,0,1,0x44,1,0,0,1,0x26,1}), false}, // no VPS
        // Temporal delimiter, sequence header, key frame; and the frame alone.
        {p::VideoCodec::av1, bytes({0x12,0, 0x0a,1,0x00, 0x32,1,0x10}), true},
        {p::VideoCodec::av1, bytes({0x12,0, 0x32,1,0x10}), false},
    };
    for (const auto& c : cases) {
        HeldKeyframe f;
        f.profile.codec = c.codec;
        p::MessageHeader header{p::ChannelRole::video, ++f.sequence, aa::core::Nanoseconds{1}};
        header.video_profile = f.profile;
        header.video_session = 1;
        header.video_generation = 1;
        ASSERT_TRUE(f.outlet.on_message({header, c.unit}));
        EXPECT_EQ(f.outlet.request_idr_external("consumer_ipc").value(), !c.starts)
            << static_cast<int>(c.codec) << " " << c.unit.size();
    }
}

// Whatever drops the held keyframe, requests go on.
TEST(WiredReceiver, RequestsResumeWhenTheHeldKeyframeIsDropped) {
    { // consumer replaced
        HeldKeyframe f;
        ASSERT_TRUE(f.outlet.request_startup_idr());
        ASSERT_NO_FATAL_FAILURE(f.advance(249));
        ASSERT_NO_FATAL_FAILURE(f.frame(true));
        ASSERT_NO_FATAL_FAILURE(f.advance(50));
        EXPECT_EQ(f.requests(), 1U);
        f.install();
        ASSERT_NO_FATAL_FAILURE(f.advance(1));
        EXPECT_EQ(f.requests(), 2U);
    }
    { // consumer disconnected, and back
        HeldKeyframe f;
        ASSERT_TRUE(f.outlet.request_startup_idr());
        ASSERT_NO_FATAL_FAILURE(f.frame(true));
        f.outlet.clear_producer();
        ASSERT_NO_FATAL_FAILURE(f.advance(300));
        f.install();
        ASSERT_TRUE(f.outlet.request_idr_external("consumer_ipc"));
        EXPECT_EQ(f.requests(), 2U);
    }
    { // session reset
        HeldKeyframe f;
        ASSERT_TRUE(f.outlet.request_startup_idr());
        ASSERT_NO_FATAL_FAILURE(f.frame(true));
        f.now += std::chrono::milliseconds{250};
        f.outlet.reset();
        ASSERT_TRUE(f.outlet.request_startup_idr());
        EXPECT_EQ(f.requests(), 2U);
    }
    { // backpressure overflow takes the held frames: the timer's deferred
      // request goes out at the next service
        HeldKeyframe f;
        ASSERT_NO_FATAL_FAILURE(f.frame(true));
        ASSERT_NO_FATAL_FAILURE(f.advance(130));
        f.blocked = true;
        const auto budget = aa::ipc::recommended_backpressure_budget(f.profile);
        const std::size_t overflow_burst = budget.max_bytes / (100U * 1024U) + 1U;
        for (std::size_t n = 0; n < overflow_burst; ++n) {
            ASSERT_NO_FATAL_FAILURE(f.frame(false, 100 * 1024));
        }
        ASSERT_NO_FATAL_FAILURE(f.advance(100));
        ASSERT_NO_FATAL_FAILURE(f.frame(true));
        ASSERT_NO_FATAL_FAILURE(f.advance(20, false));
        EXPECT_EQ(f.outlet.delayed_units(), 0U);
        ASSERT_TRUE(f.outlet.service_pending());
        EXPECT_EQ(f.requests(), 1U);
    }
}

// The old stream's held keyframe does not answer for a new one: neither from
// the new stream's start on, nor (no start hook: wired) from its first frame.
TEST(WiredReceiver, AHeldKeyframeOfTheStreamBeforeDoesNotStopRequests) {
    {
        HeldKeyframe f;
        ASSERT_NO_FATAL_FAILURE(f.frame(true));
        ASSERT_TRUE(f.outlet.request_startup_idr());
        EXPECT_EQ(f.requests(), 1U);
    }
    {
        HeldKeyframe f;
        ASSERT_NO_FATAL_FAILURE(f.frame(true));
        ++f.generation;
        ASSERT_NO_FATAL_FAILURE(f.frame(false));
        EXPECT_EQ(f.outlet.request_idr_external("consumer_ipc").value(), true);
        ASSERT_NO_FATAL_FAILURE(f.advance(50));
        ASSERT_NO_FATAL_FAILURE(f.frame(true)); // the new one's does
        ASSERT_NO_FATAL_FAILURE(f.advance(60));
        EXPECT_EQ(f.requests(), 1U);
    }
}

// AV1 keyframes are told by the sequence header before them; classified once,
// on the way in, a held stream reads like a direct one.
TEST(WiredReceiver, AHeldAv1KeyframeIsClassifiedInArrivalOrder) {
    for (const bool held : {false, true}) {
        HeldKeyframe f;
        f.profile.codec = p::VideoCodec::av1;
        if (!held) { f.outlet.set_presentation_delay(std::chrono::milliseconds{0}); }
        const auto send = [&](std::vector<std::byte> payload) {
            p::MessageHeader header{p::ChannelRole::video, ++f.sequence, aa::core::Nanoseconds{1}};
            header.video_profile = f.profile;
            header.video_session = 1;
            header.video_generation = 1;
            ASSERT_TRUE(f.outlet.on_message({header, payload}));
        };
        // Reduced-still sequence header, then a frame that is a keyframe only
        // under it; the stream's new generation forgets it.
        ASSERT_NO_FATAL_FAILURE(send({std::byte{0x0a}, std::byte{1}, std::byte{0x08},
                                      std::byte{0x32}, std::byte{1}, std::byte{0xff}}));
        ASSERT_NO_FATAL_FAILURE(send({std::byte{0x32}, std::byte{1}, std::byte{0xff}}));
        ASSERT_NO_FATAL_FAILURE(f.advance(120));
        for (int n = 0; n < 2; ++n) {
            const auto received = f.pair->consumer.receive(aa::core::Milliseconds{0});
            ASSERT_TRUE(received);
            ASSERT_EQ(received.value(), aa::ipc::ReceiveStatus::complete);
            EXPECT_TRUE(f.pair->consumer.access_unit().idr) << held << n;
        }
    }
}

// --- PR 3 (#85, docs/gpu-video.md §13): large access units over real IPC ---

namespace {

// Constrain the real AF_UNIX SOCK_SEQPACKET send buffer to a reproducible small
// grant (smaller than any large AU) so multi-fragment AUs genuinely exercise
// socket backpressure and incremental consumer draining.
void constrain_socket_send_buffer(int fd, int requested_bytes = 64 * 1024) {
    ASSERT_EQ(::setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &requested_bytes, sizeof(requested_bytes)), 0);
    int granted = 0;
    socklen_t len = sizeof(granted);
    ASSERT_EQ(::getsockopt(fd, SOL_SOCKET, SO_SNDBUF, &granted, &len), 0);
    ASSERT_GT(granted, 0);
    ASSERT_LT(static_cast<std::size_t>(granted), aa::videotest::kLargeAu600KiB);
}

// Pumps consumer fragments and outlet service_pending() on a fake clock until
// `expected_count` complete AUs arrive or the step bound is hit. Returns all
// received AUs in order.
std::vector<aa::ipc::VideoAccessUnit> drain_outlet_and_consumer(
    VideoOutlet& outlet,
    aa::ipc::VideoConsumer& consumer,
    std::chrono::steady_clock::time_point& clock,
    std::size_t expected_count,
    std::chrono::milliseconds step_ms = std::chrono::milliseconds{1}) {
    std::vector<aa::ipc::VideoAccessUnit> received;
    for (int iter = 0; iter < 4096 && received.size() < expected_count; ++iter) {
        // Drain every datagram currently queued in the kernel socket.
        for (;;) {
            auto r = consumer.receive(Milliseconds{0});
            if (!r) {
                EXPECT_EQ(r.error().code(), aa::ErrorCode::timeout)
                    << aa::to_string(r.error().code());
                break;
            }
            if (r.value() == aa::ipc::ReceiveStatus::complete) {
                received.push_back(consumer.access_unit());
            }
        }
        if (received.size() >= expected_count) {
            break;
        }
        if (!outlet.has_pending()) {
            break;
        }
        clock += step_ms;
        const auto serviced = outlet.service_pending();
        EXPECT_TRUE(serviced) << aa::to_string(serviced.error().code());
    }
    return received;
}

std::vector<std::byte> make_p_frame(p::VideoCodec codec, std::size_t bytes, std::byte fill) {
    std::vector<std::byte> out(bytes, fill);
    out[0] = std::byte{0x00};
    out[1] = std::byte{0x00};
    out[2] = std::byte{0x00};
    out[3] = std::byte{0x01};
    if (codec == p::VideoCodec::h264) {
        out[4] = std::byte{0x41}; // non-IDR slice
    } else {
        out[4] = std::byte{0x02}; // HEVC TRAIL_R (type 1)
        out[5] = std::byte{0x01};
    }
    return out;
}

} // namespace

TEST(WiredReceiver, LargeAuFixturePadsAndParsesExactSizes) {
    struct Case final {
        p::VideoCodec codec;
        std::size_t size;
    };
    const std::vector<Case> cases{
        {p::VideoCodec::h264, aa::videotest::kLargeAu600KiB},
        {p::VideoCodec::h264, aa::videotest::kLargeAu1080pMinBytes},
        {p::VideoCodec::h264, aa::ipc::kMaxAccessUnitBytes},
        {p::VideoCodec::h264, aa::ipc::kMaxAccessUnitBytes + 1U},
        {p::VideoCodec::h265, aa::videotest::kLargeAu600KiB},
        {p::VideoCodec::h265, aa::videotest::kLargeAu1440pMinBytes},
        {p::VideoCodec::h265, aa::ipc::kMaxAccessUnitBytes},
        {p::VideoCodec::h265, aa::ipc::kMaxAccessUnitBytes + 1U},
    };
    for (const auto& c : cases) {
        SCOPED_TRACE(std::string{p::codec_name(c.codec)} + ":" + std::to_string(c.size));
        const auto au = aa::videotest::make_padded_keyframe(c.codec, c.size);
        ASSERT_EQ(au.size(), c.size);
        const auto parsed = aa::videotest::parse_and_verify_annex_b(au, c.codec);
        EXPECT_TRUE(parsed.ok);
        EXPECT_EQ(parsed.filler_nals, 1U);
        EXPECT_TRUE(aa::wired_receiver::is_idr_au(au, c.codec));
        EXPECT_TRUE(aa::wired_receiver::carries_decoder_start(au, c.codec));
    }
}

TEST(WiredReceiver, LargeAusTraverseRealOutletAndConsumerUnderConstrainedSocketAndEagain) {
    struct Case final {
        p::VideoProfile profile;
        std::size_t key_bytes;
        std::uint32_t negotiated_max_au;
        bool inject_eagain_before_frag0;
        bool queue_trailing_p_frame;
    };
    const std::vector<Case> cases{
        // 600 KiB cases (both 1080p H.264 and 1440p H.265)
        {{1920, 1080, 60, p::VideoCodec::h264}, aa::videotest::kLargeAu600KiB, aa::ipc::kMaxAccessUnitBytes, true, true},
        {{2560, 1440, 60, p::VideoCodec::h265}, aa::videotest::kLargeAu600KiB, aa::ipc::kMaxAccessUnitBytes, false, true},
        // 728 KiB at 1080p60 and 1080p30
        {{1920, 1080, 60, p::VideoCodec::h264}, aa::videotest::kLargeAu1080pMinBytes, aa::ipc::kMaxAccessUnitBytes, true, true},
        {{1920, 1080, 30, p::VideoCodec::h264}, aa::videotest::kLargeAu1080pMinBytes, aa::ipc::kMaxAccessUnitBytes, false, true},
        // 863 KiB at 1440p60 and 1440p30
        {{2560, 1440, 60, p::VideoCodec::h265}, aa::videotest::kLargeAu1440pMinBytes, aa::ipc::kMaxAccessUnitBytes, true, true},
        {{2560, 1440, 30, p::VideoCodec::h265}, aa::videotest::kLargeAu1440pMinBytes, aa::ipc::kMaxAccessUnitBytes, false, true},
        // Custom negotiated boundary (1.5 MiB) and full 4 MiB negotiated boundary
        {{1920, 1080, 60, p::VideoCodec::h264}, 1536UL * 1024UL, 1536U * 1024U, true, false},
        {{2560, 1440, 60, p::VideoCodec::h265}, aa::ipc::kMaxAccessUnitBytes, aa::ipc::kMaxAccessUnitBytes, true, false},
    };

    for (const auto& c : cases) {
        SCOPED_TRACE(std::to_string(c.profile.width) + "x" + std::to_string(c.profile.height) +
                     "@" + std::to_string(c.profile.fps) + ":" + p::codec_name(c.profile.codec) +
                     " bytes=" + std::to_string(c.key_bytes));
        auto steady_now = std::chrono::steady_clock::time_point{std::chrono::seconds{1000}};
        std::size_t idr_requests = 0;
        std::vector<std::string> logs;
        VideoOutlet outlet{[&](const std::string& line) { logs.push_back(line); }};
        outlet.set_idr_recovery({
            [] { return true; },
            [&idr_requests]() -> aa::core::Result<void> { ++idr_requests; return {}; },
            [&steady_now] { return steady_now; },
        });

        aa::ipc::NegotiatedLimits limits{};
        limits.max_access_unit_bytes = c.negotiated_max_au;
        auto pair = videotest::make_pair(limits);
        ASSERT_TRUE(pair);

        // Reapply and read back the 64 KiB SO_SNDBUF constraint on the first
        // send attempt (AFTER VideoOutlet::configure_buffer_locked has resized
        // the socket for the active profile). Track injected pre/mid EAGAINs
        // separately from real kernel EAGAINs.
        bool constraint_reapplied = false;
        int constrained_raw_grant = 0;
        std::size_t successful_prefix_sends = 0;
        bool injected_pre = !c.inject_eagain_before_frag0;
        bool injected_mid = false;
        std::size_t injected_pre_eagains = 0;
        std::size_t injected_mid_eagains = 0;
        std::size_t kernel_eagains = 0;
        pair.value().producer.set_datagram_send_for_test(
            [&](int fd, const void* buf, std::size_t len, int flags, int& out_errno) -> std::ptrdiff_t {
                if (!constraint_reapplied) {
                    constraint_reapplied = true;
                    int req = 64 * 1024;
                    EXPECT_EQ(::setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &req, sizeof(req)), 0);
                    socklen_t gl = sizeof(constrained_raw_grant);
                    EXPECT_EQ(::getsockopt(fd, SOL_SOCKET, SO_SNDBUF, &constrained_raw_grant, &gl), 0);
                }
                if (!injected_pre) {
                    injected_pre = true;
                    ++injected_pre_eagains;
                    out_errno = EAGAIN;
                    return -1;
                }
                if (!injected_mid && successful_prefix_sends == 2) {
                    injected_mid = true;
                    ++injected_mid_eagains;
                    out_errno = EAGAIN;
                    return -1;
                }
                const auto sent = ::send(fd, buf, len, flags);
                out_errno = (sent < 0) ? errno : 0;
                if (sent > 0) {
                    ++successful_prefix_sends;
                } else if (sent < 0 && (out_errno == EAGAIN || out_errno == EWOULDBLOCK)) {
                    ++kernel_eagains;
                }
                return sent;
            });
        outlet.install(std::move(pair.value().producer));

        const auto key_u8 = aa::videotest::make_padded_keyframe(c.profile.codec, c.key_bytes);
        ASSERT_EQ(key_u8.size(), c.key_bytes);
        const auto key_bytes = aa::videotest::to_std_bytes(key_u8);

        p::MessageHeader hdr{p::ChannelRole::video, 1, {100'000'000}};
        hdr.video_profile = c.profile;
        hdr.video_session = 1;
        hdr.video_generation = 1;
        ASSERT_TRUE(outlet.on_message({hdr, key_bytes}));
        EXPECT_TRUE(constraint_reapplied);
        EXPECT_GT(constrained_raw_grant, 0);
        EXPECT_LE(static_cast<std::size_t>(constrained_raw_grant), 128UL * 1024UL);
        EXPECT_TRUE(outlet.has_pending());
        EXPECT_EQ(outlet.pending_bytes(), c.key_bytes);
        if (c.inject_eagain_before_frag0) {
            EXPECT_EQ(injected_pre_eagains, 1U);
        }

        std::vector<std::uint8_t> expected_p_u8;
        std::size_t expected_aus = 1U;
        if (c.queue_trailing_p_frame) {
            // Trailing P-frame arrives 16 ms later while keyframe is still held.
            steady_now += std::chrono::milliseconds{16};
            const auto p_bytes = make_p_frame(c.profile.codec, 32 * 1024, std::byte{0x5a});
            expected_p_u8.reserve(p_bytes.size());
            for (const auto b : p_bytes) { expected_p_u8.push_back(std::to_integer<std::uint8_t>(b)); }
            hdr.sequence = 2;
            hdr.timestamp = {116'666'667};
            ASSERT_TRUE(outlet.on_message({hdr, p_bytes}));
            EXPECT_EQ(outlet.pending_units(), 2U);
            expected_aus = 2U;
        }

        // Drain within the 50 ms hold window; consumer errors must be timeouts only.
        std::vector<aa::ipc::VideoAccessUnit> received;
        for (int round = 0; round < 512 && received.size() < expected_aus; ++round) {
            for (;;) {
                auto r = pair.value().consumer.receive(Milliseconds{0});
                if (!r) {
                    EXPECT_EQ(r.error().code(), aa::ErrorCode::timeout)
                        << aa::to_string(r.error().code());
                    break;
                }
                if (r.value() == aa::ipc::ReceiveStatus::complete) {
                    received.push_back(pair.value().consumer.access_unit());
                }
            }
            if (received.size() >= expected_aus || !outlet.has_pending()) { break; }
            if (round % 4 == 3) { steady_now += std::chrono::milliseconds{1}; }
            ASSERT_TRUE(outlet.service_pending());
        }

        ASSERT_EQ(received.size(), expected_aus);
        EXPECT_TRUE(injected_mid);
        EXPECT_EQ(injected_mid_eagains, 1U);
        EXPECT_GT(kernel_eagains, 0U);
        EXPECT_TRUE(received[0].idr);
        EXPECT_EQ(received[0].payload, key_u8);
        EXPECT_EQ(received[0].profile, c.profile);
        if (c.queue_trailing_p_frame) {
            EXPECT_FALSE(received[1].idr);
            EXPECT_EQ(received[1].payload, expected_p_u8);
            EXPECT_GT(received[1].frame, received[0].frame);
            EXPECT_GT(received[1].sequence, received[0].sequence);
        }
        EXPECT_FALSE(outlet.has_pending());
        EXPECT_EQ(outlet.pending_bytes(), 0U);
        EXPECT_EQ(idr_requests, 0U);
        EXPECT_EQ(pair.value().consumer.rejected(), 0U);
        EXPECT_EQ(pair.value().consumer.suppressed(), 0U);
        EXPECT_NE(std::find_if(logs.begin(), logs.end(), [](const std::string& s) {
            return s.find("\"event\":\"video_backpressure_held\"") != std::string::npos;
        }), logs.end());
        EXPECT_NE(std::find_if(logs.begin(), logs.end(), [](const std::string& s) {
            return s.find("\"event\":\"video_backpressure_released\"") != std::string::npos;
        }), logs.end());
        EXPECT_EQ(std::count_if(logs.begin(), logs.end(), [](const std::string& s) {
            return s.find("\"event\":\"video_dropped\"") != std::string::npos;
        }), 0);
    }
}

TEST(WiredReceiver, LargeAuOverNegotiatedLimitIsRejectedTyped) {
    auto steady_now = std::chrono::steady_clock::time_point{std::chrono::seconds{1100}};
    std::size_t idr_requests = 0;
    std::vector<std::string> logs;
    VideoOutlet outlet{[&](const std::string& line) { logs.push_back(line); }};
    outlet.set_idr_recovery({
        [] { return true; },
        [&idr_requests]() -> aa::core::Result<void> { ++idr_requests; return {}; },
        [&steady_now] { return steady_now; },
    });

    aa::ipc::NegotiatedLimits limits{};
    limits.max_access_unit_bytes = 1024U * 1024U; // custom 1 MiB negotiated limit
    auto pair = videotest::make_pair(limits);
    ASSERT_TRUE(pair);
    bool force_eagain = false;
    pair.value().producer.set_datagram_send_for_test(
        [&force_eagain](int fd, const void* buf, std::size_t len, int flags, int& out_errno) -> std::ptrdiff_t {
            if (force_eagain) { out_errno = EAGAIN; return -1; }
            const auto sent = ::send(fd, buf, len, flags);
            out_errno = (sent < 0) ? errno : 0;
            return sent;
        });
    outlet.install(std::move(pair.value().producer));

    const p::VideoProfile profile{1920, 1080, 60, p::VideoCodec::h264};
    p::MessageHeader hdr{p::ChannelRole::video, 1, {100'000'000}};
    hdr.video_profile = profile;
    hdr.video_session = 1;
    hdr.video_generation = 1;

    // 1) Over-limit AU on idle producer (empty pending queue) -> typed transport_oversize_frame.
    const auto over_custom = aa::videotest::to_std_bytes(
        aa::videotest::make_padded_keyframe(p::VideoCodec::h264, limits.max_access_unit_bytes + 1U));
    const auto rejected_empty = outlet.on_message({hdr, over_custom});
    ASSERT_FALSE(rejected_empty);
    EXPECT_EQ(rejected_empty.error().code(), aa::ErrorCode::transport_oversize_frame);
    EXPECT_FALSE(outlet.has_pending());

    // 2) Over-limit AU while another AU is pending -> recovers without failing
    //    the session: emits typed diagnostic, retires the broken chain, requests
    //    a key, and accepts the next valid key once unblocked.
    force_eagain = true;
    const auto valid_key_u8 =
        aa::videotest::make_padded_keyframe(p::VideoCodec::h264, 400UL * 1024UL);
    hdr.sequence = 2;
    ASSERT_TRUE(outlet.on_message({hdr, aa::videotest::to_std_bytes(valid_key_u8)}));
    ASSERT_EQ(outlet.pending_units(), 1U);

    hdr.sequence = 3;
    ASSERT_TRUE(outlet.on_message({hdr, over_custom}));
    EXPECT_FALSE(outlet.has_pending());
    EXPECT_EQ(idr_requests, 1U);
    EXPECT_NE(std::find_if(logs.begin(), logs.end(), [](const std::string& s) {
        return s.find("\"event\":\"video_oversize_access_unit\"") != std::string::npos &&
               s.find("\"code\":\"transport_oversize_frame\"") != std::string::npos;
    }), logs.end());

    // 3) Unblock socket: dependent P-frame is suppressed (waiting_idr), then
    //    the next valid keyframe recovers cleanly.
    force_eagain = false;
    hdr.sequence = 4;
    ASSERT_TRUE(outlet.on_message({hdr, make_p_frame(p::VideoCodec::h264, 8 * 1024, std::byte{0x44})}));
    EXPECT_FALSE(pair.value().consumer.receive(Milliseconds{0}));

    steady_now += std::chrono::milliseconds{50};
    const auto recovery_u8 =
        aa::videotest::make_padded_keyframe(p::VideoCodec::h264, aa::videotest::kLargeAu1080pMinBytes);
    hdr.sequence = 5;
    ASSERT_TRUE(outlet.on_message({hdr, aa::videotest::to_std_bytes(recovery_u8)}));
    const auto received = drain_outlet_and_consumer(outlet, pair.value().consumer, steady_now, 1U);
    ASSERT_EQ(received.size(), 1U);
    EXPECT_EQ(received[0].payload, recovery_u8);
}

TEST(WiredReceiver, LargeAuBeyondHoldDeadlineExpiresFragmentsAndResyncsOnNextEligibleKey) {
    auto steady_now = std::chrono::steady_clock::time_point{std::chrono::seconds{1200}};
    std::size_t idr_requests = 0;
    std::vector<std::string> logs;
    VideoOutlet outlet{[&](const std::string& line) { logs.push_back(line); }};
    outlet.set_idr_recovery({
        [] { return true; },
        [&idr_requests]() -> aa::core::Result<void> { ++idr_requests; return {}; },
        [&steady_now] { return steady_now; },
    });

    auto pair = videotest::make_pair({});
    ASSERT_TRUE(pair);
    ASSERT_NO_FATAL_FAILURE(constrain_socket_send_buffer(pair.value().producer.native_handle()));

    bool stall_after_prefix = false;
    std::size_t prefix_sent = 0;
    pair.value().producer.set_datagram_send_for_test(
        [&](int fd, const void* buf, std::size_t len, int flags, int& out_errno) -> std::ptrdiff_t {
            if (stall_after_prefix && prefix_sent >= 3) {
                out_errno = EAGAIN;
                return -1;
            }
            const auto sent = ::send(fd, buf, len, flags);
            out_errno = (sent < 0) ? errno : 0;
            if (sent > 0 && stall_after_prefix) { ++prefix_sent; }
            return sent;
        });
    outlet.install(std::move(pair.value().producer));

    const p::VideoProfile profile{2560, 1440, 60, p::VideoCodec::h265};
    p::MessageHeader hdr{p::ChannelRole::video, 1, {100'000'000}};
    hdr.video_profile = profile;
    hdr.video_session = 1;
    hdr.video_generation = 1;

    // Start with a healthy 863 KiB keyframe so the stream is active.
    const auto key1_u8 =
        aa::videotest::make_padded_keyframe(p::VideoCodec::h265, aa::videotest::kLargeAu1440pMinBytes);
    ASSERT_TRUE(outlet.on_message({hdr, aa::videotest::to_std_bytes(key1_u8)}));
    const auto got1 = drain_outlet_and_consumer(outlet, pair.value().consumer, steady_now, 1U,
                                                std::chrono::milliseconds{0});
    ASSERT_EQ(got1.size(), 1U);
    EXPECT_EQ(got1[0].payload, key1_u8);
    EXPECT_FALSE(pair.value().consumer.waiting_idr());

    // Now stall after 3 prefix fragments of a second 863 KiB keyframe.
    stall_after_prefix = true;
    prefix_sent = 0;
    hdr.sequence = 2;
    hdr.timestamp = {116'666'667};
    ASSERT_TRUE(outlet.on_message({hdr, aa::videotest::to_std_bytes(key1_u8)}));
    ASSERT_EQ(prefix_sent, 3U);
    ASSERT_EQ(outlet.pending_units(), 1U);

    // At 49 ms (< 50 ms hold window): still held, no drop, no IDR request.
    steady_now += std::chrono::milliseconds{49};
    ASSERT_TRUE(outlet.service_pending());
    EXPECT_TRUE(outlet.has_pending());
    EXPECT_EQ(idr_requests, 0U);

    // At 50 ms (== max_age): fragment expiry, bounded loss, waiting_idr, IDR request.
    steady_now += std::chrono::milliseconds{1};
    ASSERT_TRUE(outlet.service_pending());
    EXPECT_FALSE(outlet.has_pending());
    EXPECT_EQ(outlet.pending_bytes(), 0U);
    EXPECT_EQ(idr_requests, 1U);
    EXPECT_NE(std::find_if(logs.begin(), logs.end(), [](const std::string& s) {
        return s.find("\"event\":\"video_dropped\",\"reason\":\"backpressure\"") != std::string::npos;
    }), logs.end());

    // Unblock socket: consumer consumes the 3 orphaned prefix fragments, then a
    // non-IDR P-frame is suppressed on the producer side (waiting_idr).
    stall_after_prefix = false;
    hdr.sequence = 3;
    hdr.timestamp = {133'333'333};
    ASSERT_TRUE(outlet.on_message({hdr, make_p_frame(p::VideoCodec::h265, 16 * 1024, std::byte{0x44})}));
    const auto during_loss = drain_outlet_and_consumer(outlet, pair.value().consumer, steady_now, 1U,
                                                       std::chrono::milliseconds{0});
    EXPECT_TRUE(during_loss.empty());

    // Next eligible large recovery key (863 KiB) resyncs both producer and consumer.
    steady_now += std::chrono::milliseconds{20};
    const auto recovery_u8 =
        aa::videotest::make_padded_keyframe(p::VideoCodec::h265, aa::videotest::kLargeAu1440pMinBytes);
    hdr.sequence = 4;
    hdr.timestamp = {150'000'000};
    ASSERT_TRUE(outlet.on_message({hdr, aa::videotest::to_std_bytes(recovery_u8)}));
    const auto recovered = drain_outlet_and_consumer(outlet, pair.value().consumer, steady_now, 1U,
                                                     std::chrono::milliseconds{0});
    ASSERT_EQ(recovered.size(), 1U);
    EXPECT_TRUE(recovered[0].idr);
    EXPECT_EQ(recovered[0].payload, recovery_u8);
    EXPECT_FALSE(pair.value().consumer.waiting_idr());
    EXPECT_GE(pair.value().consumer.resyncs(), 2U); // initial + post-expiry resync
    EXPECT_NE(std::find_if(logs.begin(), logs.end(), [](const std::string& s) {
        return s.find("\"event\":\"idr_recovered\"") != std::string::npos;
    }), logs.end());
}

TEST(WiredReceiver, RepeatedLargeRecoveryKeysAndDisconnectReconnect) {
    auto steady_now = std::chrono::steady_clock::time_point{std::chrono::seconds{1300}};
    std::size_t idr_requests = 0;
    std::vector<std::string> logs;
    VideoOutlet outlet{[&](const std::string& line) { logs.push_back(line); }};
    outlet.set_idr_recovery({
        [] { return true; },
        [&idr_requests]() -> aa::core::Result<void> { ++idr_requests; return {}; },
        [&steady_now] { return steady_now; },
    });

    auto pair1 = videotest::make_pair({});
    ASSERT_TRUE(pair1);
    ASSERT_NO_FATAL_FAILURE(constrain_socket_send_buffer(pair1.value().producer.native_handle()));
    bool block_all = false;
    pair1.value().producer.set_datagram_send_for_test(
        [&block_all](int fd, const void* buf, std::size_t len, int flags, int& out_errno) -> std::ptrdiff_t {
            if (block_all) { out_errno = EAGAIN; return -1; }
            const auto sent = ::send(fd, buf, len, flags);
            out_errno = (sent < 0) ? errno : 0;
            return sent;
        });
    outlet.install(std::move(pair1.value().producer));

    const p::VideoProfile profile{1920, 1080, 60, p::VideoCodec::h264};
    const auto key_u8 =
        aa::videotest::make_padded_keyframe(p::VideoCodec::h264, aa::videotest::kLargeAu1080pMinBytes);
    const auto key_bytes = aa::videotest::to_std_bytes(key_u8);

    p::MessageHeader hdr{p::ChannelRole::video, 0, {100'000'000}};
    hdr.video_profile = profile;
    hdr.video_session = 1;
    hdr.video_generation = 1;

    // 1) Three repeated overflow -> large recovery key cycles.
    for (int cycle = 0; cycle < 3; ++cycle) {
        block_all = true;
        hdr.sequence += 1;
        hdr.timestamp.count += 16'666'667;
        ASSERT_TRUE(outlet.on_message({hdr, key_bytes}));
        ASSERT_EQ(outlet.pending_bytes(), key_u8.size());
        steady_now += std::chrono::milliseconds{50};
        ASSERT_TRUE(outlet.service_pending());
        EXPECT_FALSE(outlet.has_pending());
        EXPECT_EQ(outlet.pending_bytes(), 0U);

        block_all = false;
        steady_now += std::chrono::milliseconds{300};
        hdr.sequence += 1;
        hdr.timestamp.count += 16'666'667;
        ASSERT_TRUE(outlet.on_message({hdr, key_bytes}));
        const auto got = drain_outlet_and_consumer(outlet, pair1.value().consumer, steady_now, 1U,
                                                   std::chrono::milliseconds{0});
        ASSERT_EQ(got.size(), 1U) << "cycle=" << cycle;
        EXPECT_EQ(got[0].payload, key_u8) << "cycle=" << cycle;
    }

    // 2) Disconnect mid-large-AU hold AFTER a real prefix crosses IPC, then
    //    reconnect a fresh consumer and verify the next large recovery key
    //    arrives byte-identical.
    {
        std::vector<std::string> disc_logs;
        VideoOutlet disc_outlet{[&](const std::string& line) { disc_logs.push_back(line); }};
        disc_outlet.set_idr_recovery({[] { return true; }, {}, [&steady_now] { return steady_now; }});
        auto pair_disc = videotest::make_pair({});
        ASSERT_TRUE(pair_disc);
        bool disc_block_after_prefix = true;
        std::size_t disc_prefix_sent = 0;
        pair_disc.value().producer.set_datagram_send_for_test(
            [&](int fd, const void* buf, std::size_t len, int flags, int& out_errno) -> std::ptrdiff_t {
                if (disc_block_after_prefix && disc_prefix_sent >= 3) {
                    out_errno = EAGAIN;
                    return -1;
                }
                const auto sent = ::send(fd, buf, len, flags);
                out_errno = (sent < 0) ? errno : 0;
                if (sent > 0 && disc_block_after_prefix) { ++disc_prefix_sent; }
                return sent;
            });
        disc_outlet.install(std::move(pair_disc.value().producer));

        hdr.sequence += 1;
        hdr.timestamp.count += 16'666'667;
        ASSERT_TRUE(disc_outlet.on_message({hdr, key_bytes}));
        ASSERT_EQ(disc_prefix_sent, 3U);
        ASSERT_EQ(disc_outlet.pending_units(), 1U);

        // Confirm a real prefix fragment crossed IPC to the consumer before disconnect.
        const auto frag = pair_disc.value().consumer.receive(Milliseconds{0});
        ASSERT_TRUE(frag);
        EXPECT_EQ(frag.value(), aa::ipc::ReceiveStatus::fragment);

        pair_disc.value().consumer.close();
        disc_block_after_prefix = false;
        ASSERT_TRUE(disc_outlet.service_pending());
        EXPECT_FALSE(disc_outlet.has_pending());
        EXPECT_EQ(disc_outlet.pending_bytes(), 0U);
        EXPECT_NE(std::find_if(disc_logs.begin(), disc_logs.end(), [](const std::string& s) {
            return s.find("\"event\":\"video_dropped\",\"reason\":\"consumer_disconnected\"") != std::string::npos;
        }), disc_logs.end());

        auto pair2 = videotest::make_pair({});
        ASSERT_TRUE(pair2);
        disc_outlet.install(std::move(pair2.value().producer));

        const auto key2_u8 =
            aa::videotest::make_padded_keyframe(p::VideoCodec::h265, aa::videotest::kLargeAu1440pMinBytes);
        hdr.video_profile = p::VideoProfile{2560, 1440, 60, p::VideoCodec::h265};
        hdr.sequence += 1;
        hdr.timestamp.count += 16'666'667;
        ASSERT_TRUE(disc_outlet.on_message({hdr, aa::videotest::to_std_bytes(key2_u8)}));
        const auto got2 = drain_outlet_and_consumer(disc_outlet, pair2.value().consumer, steady_now, 1U,
                                                    std::chrono::milliseconds{0});
        ASSERT_EQ(got2.size(), 1U);
        EXPECT_EQ(got2[0].payload, key2_u8);
        EXPECT_EQ(got2[0].profile, hdr.video_profile);
    }
}

// #259: an old stream's held or pending keyframe, or a keyframe without its
// decoder configuration, must never end a new stream's startup IDR wait.
TEST(WiredReceiver, StaleKeyframeCreditDoesNotEndNewStreamStartupWait) {
    const auto count_event = [](const std::vector<std::string>& logs, std::string_view needle) {
        return static_cast<std::size_t>(std::count_if(logs.begin(), logs.end(), [&](const std::string& s) {
            return s.find(needle) != std::string::npos;
        }));
    };

    // Case A: Stream A's keyframe is held in delayed_ (120 ms); Stream B starts
    // with a silent encoder. Releasing Stream A's keyframe 120 ms later must NOT
    // credit Stream B's startup wait or stop Stream B's IDR requests.
    {
        HeldKeyframe f;
        ASSERT_NO_FATAL_FAILURE(f.frame(true)); // Stream A keyframe held for 120 ms
        ASSERT_TRUE(f.outlet.request_startup_idr()); // Stream B starts
        EXPECT_EQ(f.requests(), 1U);
        ASSERT_NO_FATAL_FAILURE(f.advance(120)); // Stream A keyframe dispatches onto socket
        ASSERT_TRUE(receive_complete_au(f.pair->consumer).has_value());
        EXPECT_EQ(count_event(f.logs, "\"event\":\"idr_recovered\""), 0U);
        // Requests for Stream B must keep firing at +250 ms (total 120 + 130 ms).
        ASSERT_NO_FATAL_FAILURE(f.advance(130));
        EXPECT_EQ(f.requests(), 2U);
        // Stream B's own self-configuring keyframe ends the wait once dispatched.
        ++f.generation;
        ASSERT_NO_FATAL_FAILURE(f.frame(true));
        ASSERT_NO_FATAL_FAILURE(f.advance(120));
        EXPECT_EQ(count_event(f.logs, "\"event\":\"idr_recovered\""), 1U);
    }

    // Case B: Stream A's large keyframe is held in pending_queue_ under EAGAIN;
    // Stream B calls request_startup_idr(). Draining Stream A's pending keyframe
    // must NOT credit Stream B's startup wait.
    {
        auto steady_now = std::chrono::steady_clock::time_point{std::chrono::seconds{1400}};
        std::size_t idr_requests = 0;
        std::vector<std::string> logs;
        VideoOutlet outlet{[&](const std::string& line) { logs.push_back(line); }};
        outlet.set_idr_recovery({
            [] { return true; },
            [&idr_requests]() -> aa::core::Result<void> { ++idr_requests; return {}; },
            [&steady_now] { return steady_now; },
        });
        auto pair = videotest::make_pair({});
        ASSERT_TRUE(pair);
        bool force_eagain = true;
        pair.value().producer.set_datagram_send_for_test(
            [&force_eagain](int fd, const void* buf, std::size_t len, int flags, int& out_errno) -> std::ptrdiff_t {
                if (force_eagain) { out_errno = EAGAIN; return -1; }
                const auto sent = ::send(fd, buf, len, flags);
                out_errno = (sent < 0) ? errno : 0;
                return sent;
            });
        outlet.install(std::move(pair.value().producer));

        const p::VideoProfile profile{1920, 1080, 60, p::VideoCodec::h264};
        const auto key_u8 =
            aa::videotest::make_padded_keyframe(p::VideoCodec::h264, aa::videotest::kLargeAu1080pMinBytes);
        p::MessageHeader hdr{p::ChannelRole::video, 1, {100'000'000}};
        hdr.video_profile = profile;
        hdr.video_session = 1;
        hdr.video_generation = 1;
        ASSERT_TRUE(outlet.on_message({hdr, aa::videotest::to_std_bytes(key_u8)}));
        ASSERT_EQ(outlet.pending_units(), 1U);

        // Stream B starts while Stream A's large keyframe is still pending.
        ASSERT_TRUE(outlet.request_startup_idr());
        EXPECT_EQ(idr_requests, 1U);

        // Unblock socket and drain Stream A's pending keyframe within 50 ms.
        force_eagain = false;
        const auto drained = drain_outlet_and_consumer(outlet, pair.value().consumer, steady_now, 1U,
                                                       std::chrono::milliseconds{1});
        ASSERT_EQ(drained.size(), 1U);
        EXPECT_EQ(count_event(logs, "\"event\":\"idr_recovered\""), 0U);

        // At +250 ms, Stream B's startup wait is still open and requests again.
        steady_now += aa::ipc::kIdrRequestMinInterval;
        ASSERT_TRUE(outlet.service_pending());
        EXPECT_EQ(idr_requests, 2U);
    }

    // Case C: Warm same-profile restart — Stream B's own bare keyframe (without
    // repeated SPS/PPS on the AU itself, e.g. when headers crossed earlier) DOES
    // end Stream B's startup wait, while Stream A's stale keyframe does not.
    {
        auto steady_now = std::chrono::steady_clock::time_point{std::chrono::seconds{1500}};
        std::size_t idr_requests = 0;
        std::vector<std::string> logs;
        VideoOutlet outlet{[&](const std::string& line) { logs.push_back(line); }};
        outlet.set_idr_recovery({
            [] { return true; },
            [&idr_requests]() -> aa::core::Result<void> { ++idr_requests; return {}; },
            [&steady_now] { return steady_now; },
        });
        auto pair = videotest::make_pair({});
        ASSERT_TRUE(pair);
        outlet.install(std::move(pair.value().producer));

        const p::VideoProfile profile{1920, 1080, 60, p::VideoCodec::h264};
        p::MessageHeader hdr{p::ChannelRole::video, 1, {100'000'000}};
        hdr.video_profile = profile;
        hdr.video_session = 1;
        hdr.video_generation = 1;

        // Stream A dispatches a full 1080p keyframe.
        const auto full_key = aa::videotest::to_std_bytes(
            aa::videotest::make_padded_keyframe(p::VideoCodec::h264, aa::videotest::kLargeAu1080pMinBytes));
        ASSERT_TRUE(outlet.on_message({hdr, full_key}));
        ASSERT_EQ(drain_outlet_and_consumer(outlet, pair.value().consumer, steady_now, 1U,
                                            std::chrono::milliseconds{0}).size(), 1U);

        // Stream B starts on the same profile; sends bare IDR slice (warm decoder).
        ASSERT_TRUE(outlet.request_startup_idr());
        EXPECT_EQ(idr_requests, 1U);
        hdr.sequence = 2;
        hdr.video_session = 2;
        hdr.video_generation = 2;
        hdr.timestamp = {116'666'667};
        ASSERT_TRUE(outlet.on_message({hdr, wiredtest::kVideoIdr}));
        ASSERT_TRUE(receive_complete_au(pair.value().consumer).has_value());
        EXPECT_EQ(count_event(logs, "\"event\":\"idr_recovered\""), 1U);

        // Wait is closed: no further startup requests fire even 5 s later.
        steady_now += std::chrono::seconds{5};
        ASSERT_TRUE(outlet.service_pending());
        EXPECT_EQ(idr_requests, 1U);
    }

    // Case D (wired metadata transition #1 + open wait across boundary):
    // Open the wait BEFORE admitting or releasing Stream A's old due key. When
    // Stream B's first AU arrives at A's due time, A's released key must NOT
    // close the open wait; Stream B's own dispatched key MUST close it (one
    // opener, one closer).
    {
        HeldKeyframe f;
        EXPECT_EQ(f.outlet.request_idr_external("consumer_ipc").value(), true);
        EXPECT_EQ(f.requests(), 1U);
        EXPECT_EQ(count_event(f.logs, "\"event\":\"idr_wait_started\""), 1U);

        ASSERT_NO_FATAL_FAILURE(f.frame(true)); // Stream A keyframe held for 120 ms
        // Advance right to the due time of Stream A's keyframe.
        f.now += std::chrono::milliseconds{120};
        // Stream B's first AU (new generation) arrives -> advances stream_epoch_
        // BEFORE releasing Stream A's due keyframe.
        ++f.generation;
        ASSERT_NO_FATAL_FAILURE(f.frame(false));
        ASSERT_TRUE(receive_complete_au(f.pair->consumer).has_value()); // Stream A's due keyframe left
        EXPECT_EQ(count_event(f.logs, "\"event\":\"idr_recovered\""), 0U);

        // Stream B's own keyframe dispatches and closes the single open wait.
        ASSERT_NO_FATAL_FAILURE(f.frame(true));
        ASSERT_NO_FATAL_FAILURE(f.advance(120));
        EXPECT_EQ(count_event(f.logs, "\"event\":\"idr_wait_started\""), 1U);
        EXPECT_EQ(count_event(f.logs, "\"event\":\"idr_recovered\""), 1U);
    }

    // Case E (wired metadata transition #2): Stream A's keyframe is in
    // pending_queue_ under EAGAIN; Stream B's first AU arrives into delayed_
    // (new generation, no request_startup_idr). Draining Stream A's pending
    // keyframe while Stream B is held must NOT credit Stream B's recovery wait.
    {
        HeldKeyframe f;
        f.blocked = true;
        ASSERT_NO_FATAL_FAILURE(f.frame(true));  // Stream A keyframe into delayed_
        ASSERT_NO_FATAL_FAILURE(f.advance(120)); // moves Stream A keyframe into pending_queue_
        ASSERT_EQ(f.outlet.pending_units(), 1U);

        // Stream B arrives into delayed_ (new generation -> advances stream_epoch_).
        ++f.generation;
        ASSERT_NO_FATAL_FAILURE(f.frame(false));
        EXPECT_EQ(f.outlet.request_idr_external("consumer_ipc").value(), true);
        EXPECT_EQ(f.requests(), 1U);

        // Unblock socket and drain Stream A's pending keyframe while Stream B is still held.
        f.blocked = false;
        ASSERT_TRUE(f.outlet.service_pending());
        ASSERT_TRUE(receive_complete_au(f.pair->consumer).has_value());
        EXPECT_EQ(count_event(f.logs, "\"event\":\"idr_recovered\""), 0U);

        // Stream B's recovery wait stays open until Stream B's own keyframe dispatches.
        ASSERT_NO_FATAL_FAILURE(f.frame(true));
        ASSERT_NO_FATAL_FAILURE(f.advance(120));
        EXPECT_EQ(count_event(f.logs, "\"event\":\"idr_recovered\""), 1U);
    }

    // Case F: Two distinct startup requests 1 ms apart after a failed send hook
    // still honour the coordinator's 250 ms failure retry floor (boundary does
    // not reset failure backoff).
    {
        auto steady_now = std::chrono::steady_clock::time_point{std::chrono::seconds{1550}};
        std::size_t hook_attempts = 0;
        std::vector<std::string> logs;
        VideoOutlet outlet{[&](const std::string& line) { logs.push_back(line); }};
        outlet.set_idr_recovery({
            [] { return true; },
            [&hook_attempts]() -> aa::core::Result<void> {
                ++hook_attempts;
                return aa::Error{aa::ErrorCode::transport_io};
            },
            [&steady_now] { return steady_now; },
        });
        ASSERT_TRUE(outlet.request_startup_idr());
        EXPECT_EQ(hook_attempts, 1U);

        steady_now += std::chrono::milliseconds{1};
        ASSERT_TRUE(outlet.request_startup_idr());
        EXPECT_EQ(hook_attempts, 1U) << "250 ms failure retry floor must hold across starts";

        steady_now += aa::ipc::kIdrRequestMinInterval - std::chrono::milliseconds{1};
        ASSERT_TRUE(outlet.request_startup_idr());
        EXPECT_EQ(hook_attempts, 2U);
    }
}

TEST(WiredReceiver, StaleBareKeyframeReleasedFromPresentationHoldKeepsStartupWaitOpen) {
    HeldKeyframe f;
    ASSERT_NO_FATAL_FAILURE(f.frame(true));
    ASSERT_NO_FATAL_FAILURE(f.advance(120));
    ASSERT_TRUE(receive_complete_au(f.pair->consumer).has_value());
    ASSERT_NO_FATAL_FAILURE(f.frame(true, 1024, /*bare=*/true));
    ASSERT_TRUE(f.outlet.request_startup_idr());
    ASSERT_EQ(f.requests(), 1U);

    ASSERT_NO_FATAL_FAILURE(f.advance(120));
    ASSERT_TRUE(receive_complete_au(f.pair->consumer).has_value());
    ASSERT_NO_FATAL_FAILURE(f.advance(130));
    EXPECT_EQ(f.requests(), 2U);
}

TEST(WiredReceiver, StaleBareKeyframeDrainedFromPendingQueueKeepsStartupWaitOpen) {
    HeldKeyframe f;
    ASSERT_NO_FATAL_FAILURE(f.frame(true));
    ASSERT_NO_FATAL_FAILURE(f.advance(120));
    ASSERT_TRUE(receive_complete_au(f.pair->consumer).has_value());
    f.blocked = true;
    ASSERT_NO_FATAL_FAILURE(f.frame(true, 1024, /*bare=*/true));
    ASSERT_NO_FATAL_FAILURE(f.advance(120));
    ASSERT_EQ(f.outlet.pending_units(), 1U);
    ASSERT_TRUE(f.outlet.request_startup_idr());
    ASSERT_EQ(f.requests(), 1U);

    f.blocked = false;
    ASSERT_TRUE(f.outlet.service_pending());
    ASSERT_TRUE(receive_complete_au(f.pair->consumer).has_value());
    ASSERT_NO_FATAL_FAILURE(f.advance(250));
    EXPECT_EQ(f.requests(), 2U);
}

// Item 4: Over-cap AU while blocked through the real AvSink preserves the AAP
// ACK, keeps the phone session alive, emits the typed diagnostic, retires the
// broken chain, and recovers on the next valid keyframe.
TEST(WiredReceiver, OverCapAuWhileBlockedKeepsAvSinkAckAndRecoversOnNextKey) {
    using namespace std::chrono_literals;
    aa::session::test::MapTrustStore trust;
    const aa::trust::PhoneIdentity phone{"overcap-blocked-avsink-phone"};
    trust.set(phone, aa::trust::Decision::approved);
    aa::session::test::ManualClock clock;
    wiredtest::CaptureSink capture;
    aa::diagnostics::Diagnostics diagnostics{capture};
    wiredtest::ScriptedTransport transport;
    std::vector<std::string> logs;
    VideoOutlet outlet{[&](const std::string& line) { logs.push_back(line); }};
    aa::app::WiredSessionConfig config;
    config.lifecycle.link = aa::session::LinkKind::wired;
    aa::app::WiredSession session{{trust, clock, diagnostics}, config};
    auto steady_now = std::chrono::steady_clock::time_point{1600s};
    outlet.set_idr_recovery({
        [&] { return session.video_projecting(); },
        [&] { return session.request_video_idr(); },
        [&] { return steady_now; },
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

    const auto receive_aap = [&](std::vector<std::byte> payload) {
        auto frames = tr::encode_message({99, tr::MessageKind::specific, std::move(payload)},
                                         tr::Encryption::encrypted, cipher);
        ASSERT_TRUE(frames);
        const auto count = frames.value().size();
        for (auto& frame : frames.value()) { transport.push_inbound(std::move(frame)); }
        for (std::size_t i = 0; i < count; ++i) {
            ASSERT_TRUE(session.poll_transport());
        }
    };
    const auto make_av_data = [](std::uint64_t ts_us, std::span<const std::uint8_t> body) {
        std::vector<std::byte> out(10, std::byte{0});
        for (std::size_t i = 0; i < 8; ++i) {
            out[2U + i] = static_cast<std::byte>((ts_us >> (56U - 8U * i)) & 0xFFU);
        }
        out.reserve(out.size() + body.size());
        for (const auto b : body) { out.push_back(static_cast<std::byte>(b)); }
        return out;
    };

    ASSERT_NO_FATAL_FAILURE(receive_aap(p::encode(p::AvSinkSetup{p::AvSinkCodec::h264}).value()));
    ASSERT_NO_FATAL_FAILURE(receive_aap(p::encode(p::AvSinkStart{1, 0}).value()));
    ASSERT_TRUE(session.apply(aa::session::Event::negotiation_succeeded));
    ASSERT_TRUE(session.request_video_idr()); // enter projected video focus so AvSink forwards data

    aa::ipc::NegotiatedLimits limits{};
    limits.max_access_unit_bytes = 1024U * 1024U; // 1 MiB consumer cap
    auto pair = videotest::make_pair(limits);
    ASSERT_TRUE(pair);
    bool force_eagain = true;
    pair.value().producer.set_datagram_send_for_test(
        [&force_eagain](int fd, const void* buf, std::size_t len, int flags, int& out_errno) -> std::ptrdiff_t {
            if (force_eagain) { out_errno = EAGAIN; return -1; }
            const auto sent = ::send(fd, buf, len, flags);
            out_errno = (sent < 0) ? errno : 0;
            return sent;
        });
    outlet.install(std::move(pair.value().producer));

    // 1) Hold a valid 400 KiB AU in pending_queue_.
    const auto held_key = aa::videotest::make_padded_keyframe(p::VideoCodec::h264, 400UL * 1024UL);
    ASSERT_NO_FATAL_FAILURE(receive_aap(make_av_data(1000, held_key)));
    ASSERT_EQ(outlet.pending_units(), 1U);

    // 2) Send a 1 MiB + 1 byte AU while blocked: must NOT fail the session and
    //    must emit a real AAP AvSinkAck (session 1) plus typed diagnostic & IDR request.
    const auto sent_before = transport.sent_count();
    const auto over_cap = aa::videotest::make_padded_keyframe(
        p::VideoCodec::h264, limits.max_access_unit_bytes + 1U);
    ASSERT_NO_FATAL_FAILURE(receive_aap(make_av_data(2000, over_cap)));
    EXPECT_FALSE(session.failure());
    EXPECT_FALSE(outlet.has_pending());
    ASSERT_GT(transport.sent_count(), sent_before);
    bool saw_ack = false;
    const auto expected_ack = p::encode_av_sink_ack(1).value();
    for (std::size_t i = sent_before; i < transport.sent_count(); ++i) {
        const auto dec = tr::decode_frame(transport.sent_frames()[i]);
        ASSERT_TRUE(dec);
        const auto plain = cipher->open(dec.value().payload);
        ASSERT_TRUE(plain);
        if (plain.value() == expected_ack) { saw_ack = true; }
    }
    EXPECT_TRUE(saw_ack) << "AAP AvSinkAck must be sent for the recovered over-cap AU";
    EXPECT_EQ(outlet.idr_snapshot().total_requests, 1U);
    EXPECT_NE(std::find_if(logs.begin(), logs.end(), [](const std::string& s) {
        return s.find("\"event\":\"idr_requested\",\"source\":\"producer\",\"reason\":\"oversize_access_unit\"") != std::string::npos;
    }), logs.end());
    EXPECT_NE(std::find_if(logs.begin(), logs.end(), [](const std::string& s) {
        return s.find("\"event\":\"video_oversize_access_unit\"") != std::string::npos &&
               s.find("\"code\":\"transport_oversize_frame\"") != std::string::npos;
    }), logs.end());

    // 3) Unblock and send a valid recovery keyframe -> delivered byte-identical.
    force_eagain = false;
    steady_now += 50ms;
    const auto next_key = aa::videotest::make_padded_keyframe(
        p::VideoCodec::h264, aa::videotest::kLargeAu1080pMinBytes);
    ASSERT_NO_FATAL_FAILURE(receive_aap(make_av_data(3000, next_key)));
    const auto got = drain_outlet_and_consumer(outlet, pair.value().consumer, steady_now, 1U,
                                               std::chrono::milliseconds{0});
    ASSERT_EQ(got.size(), 1U);
    EXPECT_EQ(got[0].payload, next_key);

    // Final decode_stats must account for exactly 2 drops (1 pending + 1 over-cap).
    outlet.close();
    EXPECT_NE(std::find(logs.begin(), logs.end(), "{\"event\":\"decode_stats\",\"frame_drops\":2}"),
              logs.end());
}

// Item 5: An admitted above-tier keyframe keeps its 50 ms hold window to
// complete even when a dependent P-frame arrives while it is still draining;
// the incoming P-frame is dropped and resync is scheduled after the key completes.
TEST(WiredReceiver, AboveTierKeyKeepsHoldWhenDependentFrameArrivesAndResyncsAfterCompletion) {
    auto steady_now = std::chrono::steady_clock::time_point{std::chrono::seconds{1700}};
    std::size_t idr_requests = 0;
    std::vector<std::string> logs;
    VideoOutlet outlet{[&](const std::string& line) { logs.push_back(line); }};
    outlet.set_idr_recovery({
        [] { return true; },
        [&idr_requests]() -> aa::core::Result<void> { ++idr_requests; return {}; },
        [&steady_now] { return steady_now; },
    });

    aa::ipc::NegotiatedLimits limits{};
    limits.max_access_unit_bytes = 1536U * 1024U; // 1.5 MiB cap (above 1080p60 1 MiB tier)
    auto pair = videotest::make_pair(limits);
    ASSERT_TRUE(pair);
    bool constraint_reapplied = false;
    std::size_t kernel_eagains = 0;
    pair.value().producer.set_datagram_send_for_test(
        [&](int fd, const void* buf, std::size_t len, int flags, int& out_errno) -> std::ptrdiff_t {
            if (!constraint_reapplied) {
                constraint_reapplied = true;
                int req = 64 * 1024;
                EXPECT_EQ(::setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &req, sizeof(req)), 0);
            }
            const auto sent = ::send(fd, buf, len, flags);
            out_errno = (sent < 0) ? errno : 0;
            if (sent < 0 && (out_errno == EAGAIN || out_errno == EWOULDBLOCK)) {
                ++kernel_eagains;
            }
            return sent;
        });
    outlet.install(std::move(pair.value().producer));

    const p::VideoProfile profile{1920, 1080, 60, p::VideoCodec::h264};
    p::MessageHeader hdr{p::ChannelRole::video, 1, {100'000'000}};
    hdr.video_profile = profile;
    hdr.video_session = 1;
    hdr.video_generation = 1;

    // 1) Admit a 1.5 MiB above-tier keyframe K1 on the constrained socket.
    const auto k1_u8 = aa::videotest::make_padded_keyframe(p::VideoCodec::h264, 1536UL * 1024UL);
    ASSERT_TRUE(outlet.on_message({hdr, aa::videotest::to_std_bytes(k1_u8)}));
    ASSERT_EQ(outlet.pending_units(), 1U);
    ASSERT_EQ(outlet.pending_bytes(), k1_u8.size());
    EXPECT_GT(kernel_eagains, 0U);

    // 2) 16 ms later, dependent P1 (32 KiB) arrives while K1 is still draining:
    //    K1 MUST remain held, P1 is dropped and counted, and IDR recovery is requested.
    steady_now += std::chrono::milliseconds{16};
    hdr.sequence = 2;
    hdr.timestamp = {116'666'667};
    ASSERT_TRUE(outlet.on_message({hdr, make_p_frame(p::VideoCodec::h264, 32 * 1024, std::byte{0x5a})}));
    EXPECT_EQ(outlet.pending_units(), 1U);
    EXPECT_EQ(outlet.pending_bytes(), k1_u8.size());
    EXPECT_EQ(idr_requests, 1U);

    // 3) Consumer drains K1 within the 50 ms window -> K1 arrives byte-identical!
    //    Recovery must NOT be falsely closed by K1 (P1 after K1 was dropped).
    const auto got_k1 = drain_outlet_and_consumer(outlet, pair.value().consumer, steady_now, 1U,
                                                  std::chrono::milliseconds{0});
    ASSERT_EQ(got_k1.size(), 1U);
    EXPECT_EQ(got_k1[0].payload, k1_u8);
    EXPECT_FALSE(outlet.has_pending());
    EXPECT_EQ(std::count_if(logs.begin(), logs.end(), [](const std::string& s) {
        return s.find("\"event\":\"idr_recovered\"") != std::string::npos;
    }), 0);

    // 4) Dependent P2 (referencing dropped P1) is suppressed via waiting_idr.
    hdr.sequence = 3;
    hdr.timestamp = {133'333'333};
    ASSERT_TRUE(outlet.on_message({hdr, make_p_frame(p::VideoCodec::h264, 8 * 1024, std::byte{0x6b})}));
    EXPECT_FALSE(pair.value().consumer.receive(Milliseconds{0}));

    // 5) Recovery key K2 arrives -> delivered byte-identical and closes recovery.
    steady_now += std::chrono::milliseconds{40};
    const auto k2_u8 = aa::videotest::make_padded_keyframe(
        p::VideoCodec::h264, aa::videotest::kLargeAu1080pMinBytes);
    hdr.sequence = 4;
    hdr.timestamp = {150'000'000};
    ASSERT_TRUE(outlet.on_message({hdr, aa::videotest::to_std_bytes(k2_u8)}));
    const auto got_k2 = drain_outlet_and_consumer(outlet, pair.value().consumer, steady_now, 1U,
                                                  std::chrono::milliseconds{0});
    ASSERT_EQ(got_k2.size(), 1U);
    EXPECT_EQ(got_k2[0].payload, k2_u8);
    EXPECT_EQ(std::count_if(logs.begin(), logs.end(), [](const std::string& s) {
        return s.find("\"event\":\"idr_recovered\"") != std::string::npos;
    }), 1);

    // 6) Cross-stream presentation-hold orderings: deferred resync from Stream A
    //    must NEVER arm producer waiting_idr for Stream B or suppress Stream B's
    //    header-only (non-IDR) config AU.
    const std::vector<std::byte> b_headers{
        std::byte{0}, std::byte{0}, std::byte{0}, std::byte{1}, std::byte{0x67}, std::byte{0x42},
        std::byte{0}, std::byte{0}, std::byte{0}, std::byte{1}, std::byte{0x68}, std::byte{0xce},
    };
    std::vector<std::uint8_t> b_headers_u8;
    for (const auto b : b_headers) { b_headers_u8.push_back(std::to_integer<std::uint8_t>(b)); }

    for (const bool b_arrives_before_a_p_due : {false, true}) {
        SCOPED_TRACE(b_arrives_before_a_p_due ? "ordering2_b_before_a_p_due" : "ordering1_a_p_arms_before_b");
        auto t = std::chrono::steady_clock::time_point{std::chrono::seconds{1760}};
        std::size_t reqs = 0;
        VideoOutlet o{[](const std::string&) {}};
        o.set_idr_recovery({[] { return true; }, [&reqs]() -> aa::core::Result<void> { ++reqs; return {}; }, [&t] { return t; }});
        o.set_presentation_delay(std::chrono::milliseconds{120});
        auto p_pair = videotest::make_pair(limits);
        ASSERT_TRUE(p_pair);
        bool hold_a = true;
        p_pair.value().producer.set_datagram_send_for_test(
            [&hold_a](int fd, const void* buf, std::size_t len, int flags, int& out_errno) -> std::ptrdiff_t {
                if (hold_a) { out_errno = EAGAIN; return -1; }
                const auto sent = ::send(fd, buf, len, flags);
                out_errno = (sent < 0) ? errno : 0;
                return sent;
            });
        o.install(std::move(p_pair.value().producer));

        p::MessageHeader h{p::ChannelRole::video, 1, {100'000'000}};
        h.video_profile = profile;
        h.video_session = 1;
        h.video_generation = 1;
        // t=0: A's 1.5 MiB key enters delayed_ (due at t=120).
        ASSERT_TRUE(o.on_message({h, aa::videotest::to_std_bytes(k1_u8)}));
        // t=16: A's trailing P-frame enters delayed_ (due at t=136).
        t += std::chrono::milliseconds{16};
        h.sequence = 2;
        ASSERT_TRUE(o.on_message({h, make_p_frame(p::VideoCodec::h264, 32 * 1024, std::byte{0x5a})}));
        // t=120: A's 1.5 MiB key becomes due -> moves into pending_queue_ (enqueued at t=120).
        t += std::chrono::milliseconds{104};
        ASSERT_TRUE(o.service_pending());
        ASSERT_EQ(o.pending_units(), 1U);

        if (b_arrives_before_a_p_due) {
            // Ordering 2: at t=130 (BEFORE A's P-frame is due at t=136), Stream B's
            // header-only AU arrives into delayed_ (due at t=250), advancing stream_epoch_.
            t += std::chrono::milliseconds{10};
            h.sequence = 3;
            h.video_generation = 2;
            ASSERT_TRUE(o.on_message({h, b_headers}));
            // t=136: A's stale P-frame becomes due and hits byte pressure -> must NOT
            // arm resync or request recovery for Stream B.
            t += std::chrono::milliseconds{6};
            ASSERT_TRUE(o.service_pending());
            EXPECT_EQ(reqs, 0U);
        } else {
            // Ordering 1: at t=136, A's P-frame becomes due -> drops and arms resync for A.
            t += std::chrono::milliseconds{16};
            ASSERT_TRUE(o.service_pending());
            EXPECT_EQ(reqs, 1U);
            // t=140: Stream B's header-only AU arrives into delayed_ (due at t=260),
            // advancing stream_epoch_ and clearing A's deferred resync.
            t += std::chrono::milliseconds{4};
            h.sequence = 3;
            h.video_generation = 2;
            ASSERT_TRUE(o.on_message({h, b_headers}));
        }

        // t=145 (25 ms into A's 50 ms window): unblock and drain A's key.
        t += std::chrono::milliseconds{5};
        hold_a = false;
        const auto got_a = drain_outlet_and_consumer(o, p_pair.value().consumer, t, 1U,
                                                     std::chrono::milliseconds{0});
        ASSERT_EQ(got_a.size(), 1U);
        EXPECT_EQ(got_a[0].payload, k1_u8);

        // Advance to Stream B's due time: Stream B's header-only (non-IDR) AU MUST
        // reach the consumer unsuppressed!
        t += std::chrono::milliseconds{120};
        ASSERT_TRUE(o.service_pending());
        const auto got_b_hdr = receive_complete_au(p_pair.value().consumer);
        ASSERT_TRUE(got_b_hdr.has_value()) << "Stream B's header-only AU must not be suppressed";
        EXPECT_EQ(got_b_hdr->payload, b_headers_u8);
    }
}

// #263: on a warm restart with unchanged metadata, stream A's above-tier key is
// still draining when stream B's first key arrives and has to be dropped. A's key
// reopens the producer when it completes, so B's loss must still gate B's
// dependent frames until B's next key.
TEST(WiredReceiver, ActiveStreamKeyDroppedBehindStaleAboveTierKeyStillResyncs) {
    auto t = std::chrono::steady_clock::time_point{std::chrono::seconds{1780}};
    std::size_t reqs = 0;
    std::vector<std::string> logs;
    VideoOutlet o{[&](const std::string& line) { logs.push_back(line); }};
    o.set_idr_recovery({[] { return true; },
                        [&reqs]() -> aa::core::Result<void> { ++reqs; return {}; },
                        [&t] { return t; }});
    aa::ipc::NegotiatedLimits limits{};
    limits.max_access_unit_bytes = 1536U * 1024U;
    auto pair = videotest::make_pair(limits);
    ASSERT_TRUE(pair);
    bool blocked = true;
    pair.value().producer.set_datagram_send_for_test(
        [&blocked](int fd, const void* buf, std::size_t len, int flags, int& out_errno) -> std::ptrdiff_t {
            if (blocked) { out_errno = EAGAIN; return -1; }
            const auto sent = ::send(fd, buf, len, flags);
            out_errno = (sent < 0) ? errno : 0;
            return sent;
        });
    o.install(std::move(pair.value().producer));
    const auto recovered = [&logs] {
        return std::count_if(logs.begin(), logs.end(), [](const std::string& s) {
            return s.find("\"event\":\"idr_recovered\"") != std::string::npos;
        });
    };

    const p::VideoProfile profile{1920, 1080, 60, p::VideoCodec::h264};
    p::MessageHeader h{p::ChannelRole::video, 1, {100'000'000}};
    h.video_profile = profile;
    h.video_session = 1;
    h.video_generation = 1;
    // Stream A's above-tier key is in flight on a blocked socket.
    const auto a_key = aa::videotest::make_padded_keyframe(p::VideoCodec::h264, 1536UL * 1024UL);
    ASSERT_TRUE(o.on_message({h, aa::videotest::to_std_bytes(a_key)}));
    ASSERT_EQ(o.pending_units(), 1U);

    // Stream B starts with the same profile, session and generation; its key has
    // to be dropped behind A's.
    ASSERT_TRUE(o.request_startup_idr());
    EXPECT_EQ(reqs, 1U);
    t += std::chrono::milliseconds{10};
    const auto b_key = aa::videotest::make_padded_keyframe(p::VideoCodec::h264, 64UL * 1024UL);
    h.sequence = 2;
    ASSERT_TRUE(o.on_message({h, aa::videotest::to_std_bytes(b_key)}));
    ASSERT_EQ(o.pending_units(), 1U);

    // A's key completes inside its window. It credits nothing for B.
    blocked = false;
    t += std::chrono::milliseconds{5};
    const auto got_a = drain_outlet_and_consumer(o, pair.value().consumer, t, 1U,
                                                 std::chrono::milliseconds{0});
    ASSERT_EQ(got_a.size(), 1U);
    EXPECT_EQ(got_a[0].payload, a_key);
    EXPECT_EQ(recovered(), 0);

    // B's dependent frame must not be spliced onto A's key.
    h.sequence = 3;
    ASSERT_TRUE(o.on_message({h, make_p_frame(p::VideoCodec::h264, 8 * 1024, std::byte{0x6b})}));
    EXPECT_FALSE(pair.value().consumer.receive(Milliseconds{0}));
    EXPECT_EQ(recovered(), 0);

    // B's next key is delivered, ends the wait, and dependents flow again.
    t += std::chrono::milliseconds{40};
    const auto b_key2 = aa::videotest::make_padded_keyframe(p::VideoCodec::h264, 32UL * 1024UL);
    h.sequence = 4;
    ASSERT_TRUE(o.on_message({h, aa::videotest::to_std_bytes(b_key2)}));
    const auto got_b = receive_complete_au(pair.value().consumer);
    ASSERT_TRUE(got_b.has_value());
    EXPECT_EQ(got_b->payload, b_key2);
    EXPECT_EQ(recovered(), 1);
    h.sequence = 5;
    ASSERT_TRUE(o.on_message({h, make_p_frame(p::VideoCodec::h264, 8 * 1024, std::byte{0x6c})}));
    EXPECT_TRUE(receive_complete_au(pair.value().consumer).has_value());
}

// Item 7: Positive four-codec startup through real WiredSession/AvSink/VideoOutlet/IPC
// at both 0 ms and 120 ms presentation delay.
TEST(WiredReceiver, FourCodecsStartupThroughRealAvSinkAtZeroAndHeldDelay) {
    using namespace std::chrono_literals;
    struct CodecCase final {
        p::VideoCodec codec;
        p::AvSinkCodec sink_codec;
        const char* fixture;
        bool ivf;
        bool split_config;
    };
    const CodecCase cases[] = {
        {p::VideoCodec::h264, p::AvSinkCodec::h264, "h264_1080p60_gray_1f.h264", false, true},
        {p::VideoCodec::h265, p::AvSinkCodec::h265, "h265_480p30_gray_1f.hevc", false, true},
        {p::VideoCodec::vp9, p::AvSinkCodec::vp9, "vp9_480p30_gray_1f.ivf", true, false},
        {p::VideoCodec::av1, p::AvSinkCodec::av1, "av1_480p30_gray_1f.ivf", true, true},
    };
    const auto split_annexb_headers = [](const std::vector<std::uint8_t>& stream, p::VideoCodec codec)
        -> std::pair<std::vector<std::uint8_t>, std::vector<std::uint8_t>> {
        // Find the start code of the first VCL NAL (H.264 type 1..5, H.265 type < 32).
        for (std::size_t i = 0; i + 4 < stream.size(); ++i) {
            if (stream[i] != 0 || stream[i + 1] != 0) { continue; }
            std::size_t nal = 0;
            if (stream[i + 2] == 1) { nal = i + 3; }
            else if (stream[i + 2] == 0 && stream[i + 3] == 1) { nal = i + 4; }
            else { continue; }
            const bool vcl = (codec == p::VideoCodec::h264)
                                 ? ((stream[nal] & 0x1FU) >= 1U && (stream[nal] & 0x1FU) <= 5U)
                                 : (((stream[nal] >> 1U) & 0x3FU) < 32U);
            if (vcl) {
                return {{stream.begin(), stream.begin() + static_cast<std::ptrdiff_t>(i)},
                        {stream.begin() + static_cast<std::ptrdiff_t>(i), stream.end()}};
            }
        }
        return {{}, stream};
    };

    for (const auto hold_ms : {0ms, 120ms}) {
        for (const auto& c : cases) {
            SCOPED_TRACE(std::string{p::codec_name(c.codec)} + " hold=" + std::to_string(hold_ms.count()) + "ms");
            auto raw = aa::videotest::load_media_fixture(c.fixture);
            if (c.ivf) {
                ASSERT_GT(raw.size(), 44U);
                raw.erase(raw.begin(), raw.begin() + 44);
            }
            std::vector<std::uint8_t> cfg_u8;
            std::vector<std::uint8_t> key_u8 = raw;
            if (c.split_config) {
                if (c.codec == p::VideoCodec::av1) {
                    // Split first OBU (sequence header or TD+seq) as codec config.
                    // av1_480p30_gray_1f.ivf starts with TD (2 B) + seq_hdr OBU.
                    std::size_t pos = 0;
                    while (pos < raw.size()) {
                        const auto hdr_b = raw[pos];
                        const auto type = (hdr_b >> 3U) & 15U;
                        if (type == 3U || type == 6U) { break; }
                        ++pos;
                        if (hdr_b & 4U) { ++pos; }
                        std::size_t len = 0;
                        for (unsigned b = 0; b < 8 && pos < raw.size(); ++b) {
                            const auto v = raw[pos++];
                            len |= static_cast<std::size_t>(v & 127U) << (b * 7U);
                            if ((v & 128U) == 0) { break; }
                        }
                        pos += len;
                    }
                    cfg_u8.assign(raw.begin(), raw.begin() + static_cast<std::ptrdiff_t>(pos));
                    key_u8.assign(raw.begin() + static_cast<std::ptrdiff_t>(pos), raw.end());
                } else {
                    std::tie(cfg_u8, key_u8) = split_annexb_headers(raw, c.codec);
                }
                ASSERT_FALSE(cfg_u8.empty());
                ASSERT_FALSE(key_u8.empty());
            }

            aa::session::test::MapTrustStore trust;
            const aa::trust::PhoneIdentity phone{"four-codec-startup-phone"};
            trust.set(phone, aa::trust::Decision::approved);
            aa::session::test::ManualClock clock;
            wiredtest::CaptureSink capture;
            aa::diagnostics::Diagnostics diagnostics{capture};
            wiredtest::ScriptedTransport transport;
            std::vector<std::string> logs;
            VideoOutlet outlet{[&](const std::string& line) { logs.push_back(line); }};
            aa::app::WiredSessionConfig config;
            config.lifecycle.link = aa::session::LinkKind::wireless;
            config.on_video_start = [&] { return outlet.request_startup_idr(); };
            aa::app::WiredSession session{{trust, clock, diagnostics}, config};
            auto steady_now = std::chrono::steady_clock::time_point{1800s};
            outlet.set_idr_recovery({
                [&] { return session.video_projecting(); },
                [&] { return session.request_video_idr(); },
                [&] { return steady_now; },
            });
            outlet.set_presentation_delay(hold_ms);

            auto services = wiredtest::golden_services();
            for (auto& svc : services) {
                if (svc.role == p::ChannelRole::video) {
                    auto& vc = std::get<p::VideoConfiguration>(svc.configuration);
                    vc.profiles = {p::VideoProfile{800, 480, 30, c.codec}};
                }
            }
            ASSERT_TRUE(session.configure(std::move(services)));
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

            const auto receive_aap = [&](std::vector<std::byte> payload) {
                auto frames = tr::encode_message({99, tr::MessageKind::specific, std::move(payload)},
                                                 tr::Encryption::encrypted, cipher);
                ASSERT_TRUE(frames);
                for (auto& frame : frames.value()) { transport.push_inbound(std::move(frame)); }
                ASSERT_TRUE(session.poll_transport());
            };
            ASSERT_NO_FATAL_FAILURE(receive_aap(p::encode(p::AvSinkSetup{c.sink_codec}).value()));
            if (!cfg_u8.empty()) {
                std::vector<std::byte> cfg_msg{std::byte{0}, std::byte{1}};
                for (const auto b : cfg_u8) { cfg_msg.push_back(static_cast<std::byte>(b)); }
                ASSERT_NO_FATAL_FAILURE(receive_aap(std::move(cfg_msg)));
            }
            ASSERT_NO_FATAL_FAILURE(receive_aap(p::encode(p::AvSinkStart{3, 0}).value()));
            ASSERT_TRUE(session.apply(aa::session::Event::negotiation_succeeded));

            auto pair = videotest::make_pair({});
            ASSERT_TRUE(pair);
            outlet.install(std::move(pair.value().producer));

            std::vector<std::byte> data_msg(10, std::byte{0});
            data_msg[9] = std::byte{1};
            for (const auto b : key_u8) { data_msg.push_back(static_cast<std::byte>(b)); }
            ASSERT_NO_FATAL_FAILURE(receive_aap(std::move(data_msg)));

            if (hold_ms.count() > 0) {
                steady_now += hold_ms;
                ASSERT_TRUE(outlet.service_pending());
            }
            const auto got = receive_complete_au(pair.value().consumer);
            ASSERT_TRUE(got.has_value());
            EXPECT_TRUE(got->idr);
            EXPECT_EQ(got->payload, raw);

            // Startup wait is closed: no further startup requests fire.
            const auto reqs_after = outlet.idr_snapshot().total_requests;
            steady_now += 2s;
            ASSERT_TRUE(outlet.service_pending());
            EXPECT_EQ(outlet.idr_snapshot().total_requests, reqs_after);
        }
    }
}

TEST(WiredReceiver, VideoOutletIngressCountsPreIpcDropsAndMatchesDeliveredFrameIds) {
    using namespace std::chrono_literals;
    std::vector<std::string> lifecycle;
    std::vector<std::pair<std::string, std::string>> media;
    VideoOutlet outlet{[&](const std::string& line) { lifecycle.push_back(line); },
                       [&](std::string_view kind, const std::string& line) {
                           media.emplace_back(std::string{kind}, line);
                       }};
    auto now = std::chrono::steady_clock::time_point{50s};
    outlet.set_idr_recovery({{}, {}, [&] { return now; }});

    const std::vector<std::byte> non_idr{std::byte{0}, std::byte{0}, std::byte{1},
                                         std::byte{0x41}, std::byte{0x10}};

    // 1) Frame 1 dropped before any consumer attaches (no_consumer).
    ASSERT_TRUE(outlet.on_message({{p::ChannelRole::video, 1, {100}}, wiredtest::kVideoIdr}));
    // 2) Install a consumer with a 40 ms hold; Frame 2 is non-IDR and dropped as
    //    waiting_idr after release; Frame 3 is IDR and delivered across IPC.
    auto pair = videotest::make_pair({});
    ASSERT_TRUE(pair);
    outlet.install(std::move(pair.value().producer));
    outlet.set_presentation_delay(40ms);

    now += 16ms;
    ASSERT_TRUE(outlet.on_message({{p::ChannelRole::video, 2, {200}}, non_idr}));
    now += 16ms;
    ASSERT_TRUE(outlet.on_message({{p::ChannelRole::video, 3, {300}}, wiredtest::kVideoIdr}));
    // Ingress records were emitted before the hold released any frame.
    std::vector<std::string> ingress_before_release;
    for (const auto& [kind, line] : media) {
        if (kind == "video_ingress") { ingress_before_release.push_back(line); }
    }
    ASSERT_EQ(ingress_before_release.size(), 3U);
    EXPECT_EQ(ingress_before_release[0],
              "{\"event\":\"video_ingress\",\"frame\":1,\"observed_ns\":50000000000}");
    EXPECT_EQ(ingress_before_release[1],
              "{\"event\":\"video_ingress\",\"frame\":2,\"observed_ns\":50016000000}");
    EXPECT_EQ(ingress_before_release[2],
              "{\"event\":\"video_ingress\",\"frame\":3,\"observed_ns\":50032000000}");
    EXPECT_EQ(outlet.ingress_units(), 3U);

    // Release held frames: Frame 2 drops (waiting_idr), Frame 3 reaches IPC with frame=3.
    now += 50ms;
    ASSERT_TRUE(outlet.service_pending());
    const auto received = pair.value().consumer.receive(Milliseconds{500});
    ASSERT_TRUE(received);
    ASSERT_EQ(received.value(), aa::ipc::ReceiveStatus::complete);
    EXPECT_EQ(pair.value().consumer.access_unit().frame, 3U);

    // 3) Frame 4 enters the hold and is dropped on close() before ever reaching IPC.
    now += 16ms;
    ASSERT_TRUE(outlet.on_message({{p::ChannelRole::video, 4, {400}}, non_idr}));
    outlet.close();
    outlet.close(); // Idempotent: summary must be emitted once.

    EXPECT_EQ(outlet.ingress_units(), 4U);
    std::size_t ingress_records = 0;
    std::size_t ipc_sends = 0;
    for (const auto& [kind, line] : media) {
        if (kind == "video_ingress") { ++ingress_records; }
        if (kind == "video_ipc_send") { ++ipc_sends; }
    }
    EXPECT_EQ(ingress_records, 4U);
    EXPECT_EQ(ipc_sends, 1U);
    EXPECT_EQ(std::count(lifecycle.begin(), lifecycle.end(),
                         "{\"event\":\"video_ingress_summary\",\"frames\":4}"),
              1);
}

TEST(WiredReceiver, VideoOutletIngressCountsOnlyPictureUnitsForH264AndH265) {
    using aa::wired_receiver::au_has_picture;
    using namespace std::chrono_literals;

    // Direct NAL-scan checks for H.264.
    const std::vector<std::uint8_t> h264_sps_pps{
        0, 0, 0, 1, 0x67, 0x42, 0x00, 0x1F,
        0, 0, 0, 1, 0x68, 0xCE, 0x38, 0x80};
    const std::vector<std::uint8_t> h264_aud_sei{
        0, 0, 1, 0x09, 0x10, 0, 0, 1, 0x06, 0x05, 0x01};
    const std::vector<std::uint8_t> h264_sps_pps_idr{
        0, 0, 0, 1, 0x67, 0x42, 0x00, 0x1F,
        0, 0, 0, 1, 0x68, 0xCE, 0x38, 0x80,
        0, 0, 0, 1, 0x65, 0x88, 0x84};
    const std::vector<std::uint8_t> h264_p_slice{0, 0, 1, 0x41, 0x9A};
    const std::vector<std::uint8_t> trailing_zeros{0, 0, 1, 0x00, 0x00};

    EXPECT_FALSE(au_has_picture(std::span<const std::uint8_t>{}, p::VideoCodec::h264));
    EXPECT_FALSE(au_has_picture(h264_sps_pps, p::VideoCodec::h264));
    EXPECT_FALSE(au_has_picture(h264_aud_sei, p::VideoCodec::h264));
    EXPECT_FALSE(au_has_picture(trailing_zeros, p::VideoCodec::h264));
    EXPECT_TRUE(au_has_picture(h264_sps_pps_idr, p::VideoCodec::h264));
    EXPECT_TRUE(au_has_picture(h264_p_slice, p::VideoCodec::h264));

    // Direct NAL-scan checks for H.265 (VCL types 0..31, non-VCL types 32..63).
    const std::vector<std::uint8_t> h265_vps_sps_pps{
        0, 0, 0, 1, 0x40, 0x01, 0x0C,
        0, 0, 0, 1, 0x42, 0x01, 0x01,
        0, 0, 0, 1, 0x44, 0x01, 0xC0};
    const std::vector<std::uint8_t> h265_aud_sei{
        0, 0, 1, 0x46, 0x01, 0x10, 0, 0, 1, 0x4E, 0x01, 0x05};
    const std::vector<std::uint8_t> h265_trail_n{0, 0, 1, 0x00, 0x01, 0x10};
    const std::vector<std::uint8_t> h265_trail_r{0, 0, 1, 0x02, 0x01, 0x10};
    const std::vector<std::uint8_t> h265_vps_idr{
        0, 0, 0, 1, 0x40, 0x01, 0x0C,
        0, 0, 0, 1, 0x26, 0x01, 0xAF};

    EXPECT_FALSE(au_has_picture(h265_vps_sps_pps, p::VideoCodec::h265));
    EXPECT_FALSE(au_has_picture(h265_aud_sei, p::VideoCodec::h265));
    EXPECT_FALSE(au_has_picture(trailing_zeros, p::VideoCodec::h265));
    EXPECT_TRUE(au_has_picture(h265_trail_n, p::VideoCodec::h265));
    EXPECT_TRUE(au_has_picture(h265_trail_r, p::VideoCodec::h265));
    EXPECT_TRUE(au_has_picture(h265_vps_idr, p::VideoCodec::h265));

    // Repro replay: 300 H.264 pictures + 20 timed SPS/PPS-only DATA units.
    // Only the 300 pictures increment ingress_units_ / emit video_ingress and
    // video_ingress_summary, keeping the delivery denominator exact.
    const auto to_bytes = [](const std::vector<std::uint8_t>& src) {
        std::vector<std::byte> out;
        out.reserve(src.size());
        for (const auto b : src) { out.push_back(static_cast<std::byte>(b)); }
        return out;
    };
    const auto cfg_h264 = to_bytes(h264_sps_pps);
    const auto idr_h264 = to_bytes(h264_sps_pps_idr);
    const auto p_h264 = to_bytes(h264_p_slice);

    {
        std::vector<std::string> lifecycle;
        std::vector<std::pair<std::string, std::string>> media;
        VideoOutlet outlet{[&](const std::string& line) { lifecycle.push_back(line); },
                           [&](std::string_view kind, const std::string& line) {
                               media.emplace_back(std::string{kind}, line);
                           }};
        auto now = std::chrono::steady_clock::time_point{100s};
        outlet.set_idr_recovery({{}, {}, [&] { return now; }});
        auto pair = videotest::make_pair({});
        ASSERT_TRUE(pair);
        outlet.install(std::move(pair.value().producer));

        p::MessageHeader hdr{p::ChannelRole::video, 1, {100}};
        hdr.video_profile = p::VideoProfile{1280, 720, 30, p::VideoCodec::h264};
        std::uint64_t seq = 0;
        for (int i = 0; i < 300; ++i) {
            if (i % 15 == 0) {
                hdr.sequence = ++seq;
                ASSERT_TRUE(outlet.on_message({hdr, cfg_h264}));
                std::vector<aa::ipc::VideoAccessUnit> drained;
                drain_available_aus(pair.value().consumer, drained);
            }
            hdr.sequence = ++seq;
            ASSERT_TRUE(outlet.on_message({hdr, i == 0 ? idr_h264 : p_h264}));
            std::vector<aa::ipc::VideoAccessUnit> drained;
            drain_available_aus(pair.value().consumer, drained);
            now += 33ms;
        }
        outlet.close();

        EXPECT_EQ(outlet.ingress_units(), 300U);
        std::size_t ingress_records = 0;
        for (const auto& [kind, line] : media) {
            if (kind == "video_ingress") { ++ingress_records; }
        }
        EXPECT_EQ(ingress_records, 300U);
        EXPECT_EQ(std::count(lifecycle.begin(), lifecycle.end(),
                             "{\"event\":\"video_ingress_summary\",\"frames\":300}"),
                  1);
    }

    // H.265 stream: timed VPS/SPS/PPS-only units are excluded while IRAP/TRAIL
    // pictures are counted and summarized accurately.
    {
        std::vector<std::string> lifecycle;
        std::vector<std::pair<std::string, std::string>> media;
        VideoOutlet outlet{[&](const std::string& line) { lifecycle.push_back(line); },
                           [&](std::string_view kind, const std::string& line) {
                               media.emplace_back(std::string{kind}, line);
                           }};
        p::MessageHeader hdr{p::ChannelRole::video, 1, {100}};
        hdr.video_profile = p::VideoProfile{1920, 1080, 60, p::VideoCodec::h265};
        ASSERT_TRUE(outlet.on_message({hdr, to_bytes(h265_vps_sps_pps)}));
        hdr.sequence = 2;
        ASSERT_TRUE(outlet.on_message({hdr, to_bytes(h265_vps_idr)}));
        hdr.sequence = 3;
        ASSERT_TRUE(outlet.on_message({hdr, to_bytes(h265_aud_sei)}));
        hdr.sequence = 4;
        ASSERT_TRUE(outlet.on_message({hdr, to_bytes(h265_trail_r)}));
        outlet.close();

        EXPECT_EQ(outlet.ingress_units(), 2U);
        std::vector<std::string> ingress_lines;
        for (const auto& [kind, line] : media) {
            if (kind == "video_ingress") { ingress_lines.push_back(line); }
        }
        ASSERT_EQ(ingress_lines.size(), 2U);
        EXPECT_TRUE(ingress_lines[0].find("\"frame\":2,") != std::string::npos);
        EXPECT_TRUE(ingress_lines[1].find("\"frame\":4,") != std::string::npos);
        EXPECT_EQ(std::count(lifecycle.begin(), lifecycle.end(),
                             "{\"event\":\"video_ingress_summary\",\"frames\":2}"),
                  1);
    }

    // Config-only stream with zero pictures still emits a consistent summary (0).
    {
        std::vector<std::string> lifecycle;
        VideoOutlet outlet{[&](const std::string& line) { lifecycle.push_back(line); }};
        p::MessageHeader hdr{p::ChannelRole::video, 1, {100}};
        hdr.video_profile = p::VideoProfile{1280, 720, 30, p::VideoCodec::h264};
        ASSERT_TRUE(outlet.on_message({hdr, cfg_h264}));
        outlet.close();
        EXPECT_EQ(outlet.ingress_units(), 0U);
        EXPECT_EQ(std::count(lifecycle.begin(), lifecycle.end(),
                             "{\"event\":\"video_ingress_summary\",\"frames\":0}"),
                  1);
    }
}

} // namespace
