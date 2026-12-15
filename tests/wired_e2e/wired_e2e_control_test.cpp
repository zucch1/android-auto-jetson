// SPDX-License-Identifier: GPL-3.0-or-later
#include "control_fixture.hpp"

#include <aap_protobuf/service/control/message/AudioFocusNotification.pb.h>
#include <aap_protobuf/service/control/message/ByeByeResponse.pb.h>
#include <aap_protobuf/service/control/message/ByeByeRequest.pb.h>
#include <aap_protobuf/service/control/message/NavFocusNotification.pb.h>
#include <gtest/gtest.h>

namespace {
namespace proto = aa::protocol;
namespace ctl = aap_protobuf::service::control::message;
namespace ss = aa::session;
namespace tr = aa::transport;
using wiredcontrol::WiredControl;

TEST_F(WiredControl, InBandChannelOpenResponsesUseEncryptedControlKind) {
    wiredtest::RecordingSink sink;
    ASSERT_TRUE(session.register_sink(proto::ChannelRole::video, sink));
    ASSERT_TRUE(session.announce_services());
    for (const auto channel : {std::uint8_t{99}, std::uint8_t{102}}) {
        SCOPED_TRACE(static_cast<unsigned>(channel));
        auto payload = proto::encode(proto::ChannelOpenRequest{1, proto::ServiceKey{channel}});
        ASSERT_TRUE(payload);
        auto frames = tr::encode_message({channel, tr::MessageKind::control,
                                          std::move(payload).value()},
                                         tr::Encryption::encrypted, cipher);
        ASSERT_TRUE(frames);
        for (auto& frame : frames.value()) { transport.push_inbound(std::move(frame)); }
        const auto before = transport.sent_count();
        const auto received = session.poll_transport();
        ASSERT_TRUE(received);
        EXPECT_TRUE(received.value());
        ASSERT_EQ(transport.sent_count(), before + 1);
        const auto& wire = transport.last_sent();
        ASSERT_GE(wire.size(), 2u);
        EXPECT_EQ(wire[1], std::byte{0x0f});
        const auto frame = tr::decode_frame(wire);
        ASSERT_TRUE(frame);
        EXPECT_EQ(frame.value().header.channel, channel);
        EXPECT_EQ(frame.value().header.kind, tr::MessageKind::control);
        EXPECT_EQ(frame.value().header.encryption, tr::Encryption::encrypted);
        const auto opened = cipher->open(frame.value().payload);
        ASSERT_TRUE(opened);
        const auto reply = proto::decode_channel_open_response(opened.value());
        ASSERT_TRUE(reply);
        EXPECT_EQ(reply.value().status, channel == 99 ? proto::ChannelOpenStatus::success
                                                    : proto::ChannelOpenStatus::unsupported);
    }
    EXPECT_TRUE(sink.payloads.empty());
}

TEST_F(WiredControl, ChannelZeroOpenResponseRemainsEncryptedSpecific) {
    wiredtest::RecordingSink sink;
    ASSERT_TRUE(session.register_sink(proto::ChannelRole::video, sink));
    ASSERT_TRUE(session.announce_services());
    auto payload = proto::encode(proto::ChannelOpenRequest{1, proto::ServiceKey{99}});
    ASSERT_TRUE(payload);
    const auto before = transport.sent_count();
    ASSERT_TRUE(receive(std::move(payload).value()));
    ASSERT_EQ(transport.sent_count(), before + 1);
    const auto& wire = transport.last_sent();
    ASSERT_GE(wire.size(), 2u);
    EXPECT_EQ(wire[1], std::byte{0x0b});
    const auto frame = tr::decode_frame(wire);
    ASSERT_TRUE(frame);
    EXPECT_EQ(frame.value().header.channel, 0);
    EXPECT_EQ(frame.value().header.kind, tr::MessageKind::specific);
    EXPECT_EQ(frame.value().header.encryption, tr::Encryption::encrypted);
    const auto opened = cipher->open(frame.value().payload);
    ASSERT_TRUE(opened);
    const auto reply = proto::decode_channel_open_response(opened.value());
    ASSERT_TRUE(reply);
    EXPECT_EQ(reply.value().status, proto::ChannelOpenStatus::success);
}

TEST_F(WiredControl, OrdinaryServicePayloadRemainsEncryptedSpecific) {
    const std::vector<std::byte> payload{std::byte{0x80}, std::byte{0x03}, std::byte{0x08},
                                         std::byte{0x01}};
    wiredtest::RecordingSink sink;
    ASSERT_TRUE(session.register_sink(proto::ChannelRole::video, sink));
    ASSERT_TRUE(session.announce_services());
    // Nothing goes out on a service channel the phone has not opened (#221 P2-1).
    const auto unopened = session.send_channel_payload(proto::ChannelRole::video, payload);
    ASSERT_FALSE(unopened);
    EXPECT_EQ(unopened.error().code(), aa::ErrorCode::channel_not_registered);
    auto open = proto::encode(proto::ChannelOpenRequest{1, proto::ServiceKey{99}});
    ASSERT_TRUE(open);
    ASSERT_TRUE(receive(std::move(open).value()));
    const auto before = transport.sent_count();
    ASSERT_TRUE(session.send_channel_payload(proto::ChannelRole::video, payload));
    ASSERT_EQ(transport.sent_count(), before + 1);
    const auto& wire = transport.last_sent();
    ASSERT_GE(wire.size(), 2u);
    EXPECT_EQ(wire[1], std::byte{0x0b});
    const auto frame = tr::decode_frame(wire);
    ASSERT_TRUE(frame);
    EXPECT_EQ(frame.value().header.channel, 99);
    EXPECT_EQ(frame.value().header.kind, tr::MessageKind::specific);
    EXPECT_EQ(frame.value().header.encryption, tr::Encryption::encrypted);
    const auto opened = cipher->open(frame.value().payload);
    ASSERT_TRUE(opened);
    EXPECT_EQ(opened.value(), payload);
}

TEST_F(WiredControl, Unknown255ThenPingInSameReceiveContinues) {
    auto combined = wiredtest::encrypted_control_frame({std::byte{0}, std::byte{255}});
    auto ping = proto::encode(proto::PingRequest{9876, false, {std::byte{0x77}}});
    ASSERT_TRUE(ping);
    const auto next = wiredtest::encrypted_control_frame(std::move(ping).value());
    combined.insert(combined.end(), next.begin(), next.end());
    transport.push_inbound(std::move(combined));
    const auto before = transport.sent_count();
    ASSERT_TRUE(session.poll_transport());
    EXPECT_EQ(session.unhandled_controls(), 1u);
    ASSERT_EQ(transport.sent_count(), before + 1);
    const auto frame = tr::decode_frame(transport.last_sent());
    ASSERT_TRUE(frame);
    const auto reply = proto::decode_ping_response(frame.value().payload);
    ASSERT_TRUE(reply);
    EXPECT_EQ(reply.value().timestamp, 9876);
    EXPECT_EQ(reply.value().data, (std::vector<std::byte>{std::byte{0x77}}));
    EXPECT_FALSE(session.failure());
    expect_ping();
}

TEST_F(WiredControl, NotificationsAndUnknownIdsAreCountedWithoutRepliesAndResetPerLink) {
    const std::vector<std::uint16_t> ids{12, 14, 16, 17, 19, 20, 21, 22, 23, 24, 25,
                                        26, 255, 65535, 0x1234};
    const auto before = transport.sent_count();
    for (const auto id : ids) {
        SCOPED_TRACE(id);
        ASSERT_TRUE(receive({static_cast<std::byte>(id >> 8U), static_cast<std::byte>(id & 255U)}));
    }
    EXPECT_EQ(session.unhandled_controls(), ids.size());
    EXPECT_EQ(transport.sent_count(), before);
    expect_ping();
    session.attach_transport(&transport);
    EXPECT_EQ(session.unhandled_controls(), 0u);
}

TEST_F(WiredControl, NavFocusAndVoiceNotificationDoNotKillSession) {
    const auto before = transport.sent_count();
    ASSERT_TRUE(receive({std::byte{0}, std::byte{13}, std::byte{8}, std::byte{2}}));
    ctl::NavFocusNotification reply;
    expect_encrypted_reply(14, reply);
    EXPECT_EQ(reply.focus_type(), ctl::NAV_FOCUS_PROJECTED);
    ASSERT_TRUE(receive({std::byte{0}, std::byte{17}, std::byte{8}, std::byte{1}}));
    EXPECT_EQ(transport.sent_count(), before + 1);
    EXPECT_EQ(session.unhandled_controls(), 1u);
    expect_ping();
}

TEST_F(WiredControl, AudioFocusGainTransientDuckAndReleaseReplyThenPingSurvives) {
    for (const unsigned type : {1u, 2u, 3u, 4u}) {
        SCOPED_TRACE(type);
        const auto before = transport.sent_count();
        ASSERT_TRUE(receive({std::byte{0}, std::byte{18}, std::byte{8}, static_cast<std::byte>(type)}));
        ASSERT_EQ(transport.sent_count(), before + 1);
        ctl::AudioFocusNotification reply;
        expect_encrypted_reply(19, reply);
        EXPECT_EQ(reply.focus_state(), type == 4 ? ctl::AUDIO_FOCUS_STATE_LOSS
                                                : ctl::AUDIO_FOCUS_STATE_GAIN);
        EXPECT_FALSE(reply.unsolicited());
        EXPECT_EQ(session.unhandled_controls(), 0u);
        expect_ping();
    }
}

TEST_F(WiredControl, WirelessRetirementSendsEncryptedUserSelection) {
    ASSERT_TRUE(session.apply(ss::Event::negotiation_succeeded));
    ASSERT_TRUE(session.send_wireless_goodbye());
    ctl::ByeByeRequest request;
    expect_encrypted_reply(15, request);
    EXPECT_EQ(request.reason(), ctl::USER_SELECTION);
    session.request_stop();
    EXPECT_FALSE(session.send_wireless_goodbye());
}

TEST_F(WiredControl, ByeByeRepliesBeforeGracefulStopAndDoesNotRouteFollowingPing) {
    ASSERT_TRUE(session.apply(ss::Event::negotiation_succeeded));
    auto combined = wiredtest::encrypted_control_frame(
        {std::byte{0}, std::byte{15}, std::byte{8}, std::byte{1}});
    const auto ping = wiredtest::encrypted_control_frame(proto::encode(proto::PingRequest{1, false, {}}).value());
    combined.insert(combined.end(), ping.begin(), ping.end());
    transport.push_inbound(std::move(combined));
    const auto before = transport.sent_count();
    ASSERT_TRUE(session.poll_transport());
    ASSERT_EQ(transport.sent_count(), before + 1);
    ctl::ByeByeResponse reply;
    expect_encrypted_reply(16, reply);
    EXPECT_EQ(reply.ByteSizeLong(), 0u);
    EXPECT_TRUE(session.token().stop_requested());
    EXPECT_EQ(session.state(), ss::State::stopping);
    EXPECT_FALSE(session.failure());
    EXPECT_EQ(session.pings_answered(), 0u);
    ASSERT_TRUE(session.apply(ss::Event::cleanup_finished));
    EXPECT_EQ(session.state(), ss::State::disconnected);
    EXPECT_FALSE(session.failure());
    EXPECT_FALSE(transport.is_open());
}

TEST_F(WiredControl, FailedByeByeReplyIsTerminalAndCannotReconnect) {
    ASSERT_TRUE(receive({std::byte{0}, std::byte{255}}));
    transport.fail_send_at(transport.sent_count());
    const auto result = receive({std::byte{0}, std::byte{15}, std::byte{8}, std::byte{1}});
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code(), aa::ErrorCode::transport_io);
    ASSERT_TRUE(session.failure());
    EXPECT_EQ(session.failure()->code(), aa::ErrorCode::transport_io);
    EXPECT_EQ(session.state(), ss::State::failed);
    EXPECT_TRUE(session.token().stop_requested());
    EXPECT_FALSE(session.apply(ss::Event::reconnect));
}

TEST_F(WiredControl, IgnoringUnknownDoesNotRelaxStrictParsingOrPhaseGuards) {
    ASSERT_TRUE(receive({std::byte{0}, std::byte{255}}));
    const std::vector<std::pair<std::vector<std::byte>, aa::ErrorCode>> cases{
        {{std::byte{0}}, aa::ErrorCode::invalid_argument},
        {{std::byte{0}, std::byte{4}}, aa::ErrorCode::transport_unauthorized_peer},
        {{std::byte{0}, std::byte{2}}, aa::ErrorCode::transport_unauthorized_peer},
        {{std::byte{0}, std::byte{11}}, aa::ErrorCode::protocol_malformed_message},
        {{std::byte{0}, std::byte{11}, std::byte{0xff}}, aa::ErrorCode::protocol_malformed_message},
        {{std::byte{0}, std::byte{7}}, aa::ErrorCode::protocol_malformed_message},
        {{std::byte{0}, std::byte{18}}, aa::ErrorCode::protocol_malformed_message},
        {{std::byte{0}, std::byte{18}, std::byte{8}, std::byte{9}}, aa::ErrorCode::protocol_malformed_message},
        {{std::byte{0}, std::byte{15}}, aa::ErrorCode::protocol_malformed_message},
        {{std::byte{0}, std::byte{15}, std::byte{8}, std::byte{0}}, aa::ErrorCode::protocol_malformed_message},
        {{std::byte{0}, std::byte{13}, std::byte{0xff}}, aa::ErrorCode::protocol_malformed_message},
        {{std::byte{0}, std::byte{13}, std::byte{8}, std::byte{3}}, aa::ErrorCode::protocol_malformed_message},
    };
    const auto before = transport.sent_count();
    for (const auto& [payload, expected] : cases) {
        const auto result = receive(payload);
        ASSERT_FALSE(result);
        EXPECT_EQ(result.error().code(), expected);
    }
    EXPECT_EQ(transport.sent_count(), before);
    EXPECT_EQ(session.unhandled_controls(), 1u);
    expect_ping();
    session.attach_transport(&transport);
    transport.push_inbound(wiredtest::control_frame({std::byte{0}, std::byte{2}, std::byte{1}}));
    const auto malformed_version = session.poll_transport();
    ASSERT_FALSE(malformed_version);
    EXPECT_EQ(malformed_version.error().code(), aa::ErrorCode::protocol_malformed_message);
    transport.push_inbound(wiredtest::control_frame({std::byte{0}, std::byte{3}, std::byte{1}}));
    const auto ssl_before_version = session.poll_transport();
    ASSERT_FALSE(ssl_before_version);
    EXPECT_EQ(ssl_before_version.error().code(), aa::ErrorCode::transport_unauthorized_peer);
}

TEST_F(WiredControl, ReplyEncodersRejectOutOfRangeEnums) {
    ASSERT_TRUE(receive({std::byte{0}, std::byte{255}}));
    const auto audio = proto::encode(proto::AudioFocusNotification{
        static_cast<proto::AudioFocusState>(99), false});
    ASSERT_FALSE(audio);
    EXPECT_EQ(audio.error().code(), aa::ErrorCode::protocol_malformed_message);
    const auto nav = proto::encode(proto::NavFocusNotification{static_cast<proto::NavFocusType>(99)});
    ASSERT_FALSE(nav);
    EXPECT_EQ(nav.error().code(), aa::ErrorCode::protocol_malformed_message);
}

TEST_F(WiredControl, UnknownBeforeAuthenticationDoesNotAdvanceAuthentication) {
    session.attach_transport(&transport);
    const auto before = transport.sent_count();
    const auto state = session.state();
    transport.push_inbound(wiredtest::control_frame({std::byte{0x12}, std::byte{0x34}}));
    ASSERT_TRUE(session.poll_transport());
    EXPECT_FALSE(session.authenticated());
    EXPECT_EQ(session.state(), state);
    EXPECT_EQ(session.version_responses(), 0u);
    EXPECT_EQ(session.auth_completes(), 0u);
    EXPECT_EQ(session.unhandled_controls(), 1u);
    EXPECT_EQ(transport.sent_count(), before);
}

TEST_F(WiredControl, UnknownDiagnosticsContainMetadataAndAreBoundedPerLink) {
    const auto before = capture.jsons.size();
    for (unsigned index = 0; index < 16; ++index) {
        ASSERT_TRUE(receive({std::byte{0xff}, std::byte{0xff}, std::byte{0xab}, std::byte{0xcd}}));
    }
    ASSERT_EQ(capture.jsons.size(), before + 8);
    for (std::size_t index = before; index < capture.jsons.size(); ++index) {
        EXPECT_NE(capture.jsons[index].find("\"msg_id\":65535"), std::string::npos);
        EXPECT_NE(capture.jsons[index].find("\"auth_phase\":2"), std::string::npos);
        EXPECT_NE(capture.jsons[index].find("\"payload_bytes\":4"), std::string::npos);
    }
    EXPECT_EQ(session.unhandled_controls(), 16u);
}

TEST_F(WiredControl, NavigationPolicyRevokesDeniesAndRestoresWithoutAnotherRequest) {
    ctl::NavFocusNotification reply;
    ASSERT_TRUE(receive({std::byte{0}, std::byte{13}, std::byte{8}, std::byte{2}}));
    EXPECT_EQ(session.take_navigation_request(), true);
    EXPECT_FALSE(session.take_navigation_request());
    const auto before = transport.sent_count();
    ASSERT_TRUE(session.sync_navigation_focus(false));
    ASSERT_TRUE(session.sync_navigation_focus(false));
    EXPECT_EQ(transport.sent_count(), before + 1);
    expect_encrypted_reply(14, reply);
    EXPECT_EQ(reply.focus_type(), ctl::NAV_FOCUS_NATIVE);
    ASSERT_TRUE(receive({std::byte{0}, std::byte{13}}));
    EXPECT_EQ(session.take_navigation_request(), true);
    expect_encrypted_reply(14, reply);
    EXPECT_EQ(reply.focus_type(), ctl::NAV_FOCUS_NATIVE);
    ASSERT_TRUE(session.sync_navigation_focus(true));
    expect_encrypted_reply(14, reply);
    EXPECT_EQ(reply.focus_type(), ctl::NAV_FOCUS_PROJECTED);
    ASSERT_TRUE(receive({std::byte{0}, std::byte{13}, std::byte{8}, std::byte{1}}));
    EXPECT_EQ(session.take_navigation_request(), false);
    EXPECT_EQ(transport.sent_count(), before + 4);
    expect_ping();
}

TEST_F(WiredControl, DeferredDenialFollowedByPhonePolicySendsGrant) {
    session.attach_transport(&transport);
    ASSERT_TRUE(session.sync_navigation_focus(false));
    auto owned = std::make_unique<wiredtest::FakeHandshakeCipher>();
    cipher = owned.get();
    session.attach_cipher(std::move(owned));
    wiredtest::walk_auth(session, transport);
    ASSERT_TRUE(session.authenticated());
    ASSERT_TRUE(receive({std::byte{0}, std::byte{13}, std::byte{8}, std::byte{2}}));
    ctl::NavFocusNotification reply;
    expect_encrypted_reply(14, reply);
    EXPECT_EQ(reply.focus_type(), ctl::NAV_FOCUS_NATIVE);
    const auto denied = transport.sent_count();
    ASSERT_TRUE(session.sync_navigation_focus(true));
    EXPECT_EQ(transport.sent_count(), denied + 1);
    expect_encrypted_reply(14, reply);
    EXPECT_EQ(reply.focus_type(), ctl::NAV_FOCUS_PROJECTED);
    ASSERT_TRUE(receive({std::byte{0}, std::byte{13}, std::byte{8}, std::byte{1}}));
    ASSERT_TRUE(session.sync_navigation_focus(true));
    EXPECT_EQ(transport.sent_count(), denied + 2); // A release never triggers an unsolicited grant.
}

TEST_F(WiredControl, RetiringNavigationLinkDropsUnconsumedIntentImmediately) {
    ASSERT_TRUE(session.apply(ss::Event::negotiation_succeeded));
    ASSERT_TRUE(receive({std::byte{0}, std::byte{13}}));
    ASSERT_TRUE(session.apply(ss::Event::link_lost));
    EXPECT_FALSE(session.take_navigation_request());
}

TEST_F(WiredControl, NavigationReconnectClearsIntentAndDefersPolicyUntilAuthenticated) {
    ASSERT_TRUE(receive({std::byte{0}, std::byte{13}}));
    session.attach_transport(&transport);
    EXPECT_FALSE(session.take_navigation_request());
    const auto before = transport.sent_count();
    ASSERT_TRUE(session.sync_navigation_focus(false));
    EXPECT_EQ(transport.sent_count(), before);
    auto owned = std::make_unique<wiredtest::FakeHandshakeCipher>();
    cipher = owned.get();
    session.attach_cipher(std::move(owned));
    wiredtest::walk_auth(session, transport);
    ASSERT_TRUE(session.authenticated());
    ASSERT_TRUE(session.sync_navigation_focus(false));
    ctl::NavFocusNotification reply;
    expect_encrypted_reply(14, reply);
    EXPECT_EQ(reply.focus_type(), ctl::NAV_FOCUS_NATIVE);
}

TEST_F(WiredControl, NativeNavigationReleaseIsAcknowledgedAsNative) {
    ASSERT_TRUE(receive({std::byte{0}, std::byte{13}, std::byte{8}, std::byte{1}}));
    ctl::NavFocusNotification reply;
    expect_encrypted_reply(14, reply);
    EXPECT_EQ(reply.focus_type(), ctl::NAV_FOCUS_NATIVE);
}

TEST_F(WiredControl, AbsentNavigationSelectionDefaultsToProjected) {
    ASSERT_TRUE(receive({std::byte{0}, std::byte{13}}));
    ctl::NavFocusNotification reply;
    expect_encrypted_reply(14, reply);
    EXPECT_EQ(reply.focus_type(), ctl::NAV_FOCUS_PROJECTED);
}

TEST_F(WiredControl, WirelessDisabledByeByeIsAcknowledged) { expect_modern_byebye(6); }
TEST_F(WiredControl, PowerDownByeByeIsAcknowledged) { expect_modern_byebye(7); }
TEST_F(WiredControl, UserProfileSwitchByeByeIsAcknowledged) { expect_modern_byebye(8); }

TEST_F(WiredControl, WrongTypeAlongsideValidFocusOrByeByeValueIsRejected) {
    for (const unsigned id : {13u, 15u, 18u}) {
        const auto result = receive({std::byte{0}, static_cast<std::byte>(id),
            std::byte{8}, std::byte{1}, std::byte{0x0a}, std::byte{0}});
        EXPECT_FALSE(result) << id;
        if (!result) { EXPECT_EQ(result.error().code(), aa::ErrorCode::protocol_malformed_message); }
    }
}

TEST_F(WiredControl, UnsupportedEnumAlongsideValidFocusOrByeByeValueIsRejected) {
    for (const unsigned id : {13u, 15u, 18u}) {
        const auto result = receive({std::byte{0}, static_cast<std::byte>(id),
            std::byte{8}, std::byte{1}, std::byte{8}, std::byte{99}});
        EXPECT_FALSE(result) << id;
        if (!result) { EXPECT_EQ(result.error().code(), aa::ErrorCode::protocol_malformed_message); }
    }
}
} // namespace
