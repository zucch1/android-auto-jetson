// SPDX-License-Identifier: GPL-3.0-or-later
// Pre-28 extension-tolerance separation tests (decision action item 5):
// unknown fields are classified into (1) unknown-enum/wire-type on a known tag
// [always malformed - proto2 silent-default hazard] and (2) unseen extension
// tags [policy], and the project-owned decode path keeps failing closed under
// the strict profile. The classification itself is the separation; flipping
// the extension policy is PROPOSED only (conformance report deliverable 3).

#include "../replay/conformance_wire_spec.hpp"

#include <aap_protobuf/service/Service.pb.h>
#include <aap_protobuf/service/control/message/ServiceDiscoveryResponse.pb.h>

#include "../../src/protocol/aasdk_adapter/UnknownFields.hpp"

#include <aa/protocol/Messages.hpp>

#include <array>
#include <vector>

#include <gtest/gtest.h>

namespace {
namespace proto = aa::protocol;
namespace adapter = aa::protocol::aasdk_adapter;
using aap_protobuf::service::Service;
using adapter::ExtensionPolicy;
using adapter::UnknownFieldOrigin;

std::vector<std::byte> bytes_of(std::initializer_list<int> values) {
    std::vector<std::byte> out;
    out.reserve(values.size());
    for (const int value : values) {
        out.push_back(static_cast<std::byte>(value & 0xFF));
    }
    return out;
}

std::vector<std::byte> sdr_of(const std::vector<std::byte>& service_body) {
    std::vector<std::byte> out = bytes_of({0x00, 0x06, 0x0A,
                                           static_cast<int>(service_body.size())});
    out.insert(out.end(), service_body.begin(), service_body.end());
    return out;
}

constexpr int kServiceTags[] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14};

Service parse_service(const std::vector<std::byte>& service_body) {
    Service service;
    EXPECT_TRUE(service.ParseFromArray(service_body.data(),
                                       static_cast<int>(service_body.size())));
    return service;
}

} // namespace

TEST(ConformanceTolerance, CleanEntryCarriesNoUnknownFields) {
    // Given: the spec-derived clean video service body (F-E inner Service).
    const auto service = parse_service(
        bytes_of({0x08, 0x63, 0x1A, 0x0A, 0x08, 0x03, 0x22, 0x06, 0x08, 0x02, 0x10, 0x02, 0x50, 0x03}));
    // When: the boundary classifies its unknown fields.
    const auto verdict = adapter::classify_unknown_fields(service, kServiceTags);
    // Then: nothing to classify and nothing is rejected under any policy.
    EXPECT_TRUE(verdict.empty());
    EXPECT_FALSE(verdict.rejected_under(ExtensionPolicy::reject));
    EXPECT_FALSE(verdict.rejected_under(ExtensionPolicy::tolerate));
}

TEST(ConformanceTolerance, UnseenTagIsClassifiedAsExtensionNotMalformed) {
    // Given: a well-formed Service entry carrying an unseen tag 15 (varint 5)
    // exactly as an AA 17.x descriptor extension would appear on the wire.
    const auto service = parse_service(bytes_of({0x08, 0x01, 0x78, 0x05}));
    // When: the boundary classifies it.
    const auto verdict = adapter::classify_unknown_fields(service, kServiceTags);
    // Then: it is the extension class, never the malformed class.
    ASSERT_EQ(verdict.issues.size(), 1u);
    EXPECT_EQ(verdict.issues[0].origin, UnknownFieldOrigin::extension_tag);
    EXPECT_EQ(verdict.issues[0].tag, 15);
    EXPECT_TRUE(verdict.extension_only());
    EXPECT_FALSE(verdict.malformed());
    // And: the strict profile (today's behavior) still rejects it...
    EXPECT_TRUE(verdict.rejected_under(ExtensionPolicy::reject));
    // ...while the proposed tolerant profile would not.
    EXPECT_FALSE(verdict.rejected_under(ExtensionPolicy::tolerate));
}

TEST(ConformanceTolerance, UnknownEnumOnKnownTagIsMalformedUnderEveryPolicy) {
    // Given: MediaSinkService.available_type = 99 - a codec value the pinned
    // enum lacks. Proto2 stores it as an unknown field and would silently
    // default available_type() to MEDIA_CODEC_AUDIO_PCM.
    const auto service = parse_service(bytes_of({0x08, 0x01, 0x1A, 0x02, 0x08, 0x63}));
    ASSERT_TRUE(service.has_media_sink_service());
    // Then: the classification is the malformed class at the field's own tag.
    const auto verdict =
        adapter::classify_unknown_fields(service.media_sink_service(),
                                         std::array<int, 8>{1, 2, 3, 4, 5, 6, 7, 8});
    ASSERT_EQ(verdict.issues.size(), 1u);
    EXPECT_EQ(verdict.issues[0].origin, UnknownFieldOrigin::unknown_enum_or_wiretype);
    EXPECT_EQ(verdict.issues[0].tag, 1);
    EXPECT_TRUE(verdict.malformed());
    EXPECT_FALSE(verdict.extension_only());
    // And: it is rejected even under the tolerant profile - the silent-default
    // hazard is never an extension.
    EXPECT_TRUE(verdict.rejected_under(ExtensionPolicy::tolerate));
    // And: the proto2 silent default is real (this is WHY the class exists).
    EXPECT_EQ(service.media_sink_service().available_type(),
              aap_protobuf::service::media::shared::message::MEDIA_CODEC_AUDIO_PCM);
}

TEST(ConformanceTolerance, WireTypeMismatchOnKnownTagIsMalformed) {
    // Given: MediaSinkService.available_type (tag 1, varint) sent as
    // length-delimited - the optional-field flavor of a wire-type mismatch.
    const auto service = parse_service(bytes_of({0x08, 0x01, 0x1A, 0x03, 0x0A, 0x01, 0x00}));
    ASSERT_TRUE(service.has_media_sink_service());
    EXPECT_FALSE(service.media_sink_service().has_available_type());
    // Then: the entry cannot be interpreted and classifies as malformed.
    const auto verdict =
        adapter::classify_unknown_fields(service.media_sink_service(),
                                         std::array<int, 8>{1, 2, 3, 4, 5, 6, 7, 8});
    ASSERT_EQ(verdict.issues.size(), 1u);
    EXPECT_EQ(verdict.issues[0].origin, UnknownFieldOrigin::unknown_enum_or_wiretype);
    EXPECT_TRUE(verdict.rejected_under(ExtensionPolicy::tolerate));
    // And: the required-field flavor is rejected even earlier, at parse time
    // (Service.id tag 1 as length-delimited leaves required id missing).
    Service required_mismatch;
    EXPECT_FALSE(required_mismatch.ParseFromArray(
        std::array<int, 3>{0x0A, 0x01, 0x00}.data(), 3));
}

TEST(ConformanceTolerance, DecodePathRemainsFailClosedOnBothClasses) {
    // Given: discovery responses wrapping an extension-tag entry and an
    // unknown-enum entry.
    const auto with_extension = sdr_of(bytes_of({0x08, 0x01, 0x78, 0x05}));
    const auto with_unknown_enum = sdr_of(bytes_of({0x08, 0x01, 0x1A, 0x02, 0x08, 0x63}));
    // Then: the project-owned decode path rejects both under the strict
    // profile (behavior preserved from before the separation).
    const auto ext = proto::decode_service_discovery_response(with_extension);
    ASSERT_FALSE(ext.has_value());
    EXPECT_EQ(ext.error().code(), aa::ErrorCode::protocol_malformed_message);
    const auto enum_gap = proto::decode_service_discovery_response(with_unknown_enum);
    ASSERT_FALSE(enum_gap.has_value());
    EXPECT_EQ(enum_gap.error().code(), aa::ErrorCode::protocol_malformed_message);
}

TEST(ConformanceTolerance, DecodePathStillAcceptsCleanSpecBytes) {
    // Given: the hand-derived spec response (F-E).
    // Then: the separation did not change acceptance of clean input.
    const auto decoded = proto::decode_service_discovery_response(
        conformancewire::F_E_service_discovery_response_payload);
    EXPECT_TRUE(decoded.has_value());
}

// ---- Audit L14: strictness is opt-in per call site --------------------------
//
// Only decode_auth_complete (the authentication verdict) states an explicit
// reject policy. Every other decoder keeps main's tolerant parse_body, so a
// phone that appends an extension field must still be accepted. The tests below
// append an unseen tag (99, varint 42) to a clean message of each decoder that a
// Message&-typed parse_body overload would have captured.

std::vector<std::byte> with_extension(std::vector<std::byte> payload) {
    // Tag 99 varint (0x98 0x06) value 42.
    for (const int byte : {0x98, 0x06, 0x2A}) {
        payload.push_back(static_cast<std::byte>(byte));
    }
    return payload;
}

TEST(ConformanceTolerance, TopLevelServiceDiscoveryResponseToleratesExtensionTag) {
    const auto& clean = conformancewire::F_E_service_discovery_response_payload;
    ASSERT_TRUE(proto::decode_service_discovery_response(clean).has_value());
    const auto decoded = proto::decode_service_discovery_response(with_extension(clean));
    EXPECT_TRUE(decoded.has_value());
}

TEST(ConformanceTolerance, ChannelOpenResponseToleratesExtensionTag) {
    const auto clean = proto::encode(proto::ChannelOpenResponse{proto::ChannelOpenStatus::success});
    ASSERT_TRUE(clean.has_value());
    ASSERT_TRUE(proto::decode_channel_open_response(clean.value()).has_value());
    const auto decoded = proto::decode_channel_open_response(with_extension(clean.value()));
    ASSERT_TRUE(decoded.has_value());
    EXPECT_EQ(decoded.value().status, proto::ChannelOpenStatus::success);
}

TEST(ConformanceTolerance, NavigationFocusControlWireValues) {
    // OAA NavigationFocus{Request,Response}Message: control 13/14,
    // field 1 varint. Always include the AASDK-required response field.
    for (const int value : {1, 2}) {
        const auto type = value == 1 ? proto::NavFocusType::native : proto::NavFocusType::projected;
        const auto request = proto::decode_nav_focus_request(bytes_of({0, 13, 8, value}));
        ASSERT_TRUE(request);
        EXPECT_EQ(request.value().type, type);
        const auto reply = proto::encode(proto::NavFocusNotification{type});
        ASSERT_TRUE(reply);
        EXPECT_EQ(reply.value(), bytes_of({0, 14, 8, value}));
    }
    EXPECT_FALSE(proto::decode_nav_focus_request(bytes_of({0, 13, 8, 3})));
    EXPECT_FALSE(proto::decode_nav_focus_request(bytes_of({0, 14, 8, 2})));
}

TEST(ConformanceTolerance, FocusRequestsToleratesExtensionTag) {
    // audio_focus_request (0x12): audio_focus_type = GAIN (1); nav_focus_request (0x0D):
    // focus_type = NATIVE (1).
    const auto audio = bytes_of({0x00, 0x12, 0x08, 0x01});
    ASSERT_TRUE(proto::decode_audio_focus_request(audio).has_value());
    const auto audio_ext = proto::decode_audio_focus_request(with_extension(audio));
    ASSERT_TRUE(audio_ext.has_value());
    EXPECT_EQ(audio_ext.value().type, proto::AudioFocusRequestType::gain);
    const auto nav = bytes_of({0x00, 0x0D, 0x08, 0x01});
    ASSERT_TRUE(proto::decode_nav_focus_request(nav).has_value());
    const auto nav_ext = proto::decode_nav_focus_request(with_extension(nav));
    ASSERT_TRUE(nav_ext.has_value());
    // The Focus-specific malformed class (a known tag with an uninterpretable
    // value) is still rejected exactly as on main.
    EXPECT_FALSE(proto::decode_audio_focus_request(bytes_of({0x00, 0x12, 0x08, 0x63})).has_value());
}

TEST(ConformanceTolerance, ControlPingRequestStaysTolerant) {
    const auto clean = bytes_of({0x00, 0x0B, 0x08, 0xB9, 0x60});
    ASSERT_TRUE(proto::decode_ping_request(clean).has_value());
    const auto decoded = proto::decode_ping_request(with_extension(clean));
    ASSERT_TRUE(decoded.has_value());
    EXPECT_EQ(decoded.value().timestamp, 12345);
}

TEST(ConformanceTolerance, AuthCompleteRejectsUnknownFieldsExplicitly) {
    // The one opted-in site: AuthResponse { status = 1 }.
    const auto clean = proto::encode(proto::AuthComplete{0});
    ASSERT_TRUE(clean.has_value());
    const auto accepted = proto::decode_auth_complete(clean.value());
    ASSERT_TRUE(accepted.has_value());
    EXPECT_EQ(accepted.value().status, 0);
    // Extension tag: rejected by the explicit policy.
    const auto extension = proto::decode_auth_complete(with_extension(clean.value()));
    ASSERT_FALSE(extension.has_value());
    EXPECT_EQ(extension.error().code(), aa::ErrorCode::protocol_malformed_message);
    // Known tag (1) with the wrong wire type: malformed under every policy.
    const auto wire_type = proto::decode_auth_complete(bytes_of({0x00, 0x04, 0x08, 0x00, 0x0A, 0x01, 0x00}));
    ASSERT_FALSE(wire_type.has_value());
}

TEST(ConformanceTolerance, InBandChannelOpenRequestFollowsFocusPolicy) {
    // Phones omit priority on in-band opens; that and extension tags stay accepted.
    const auto omitted = bytes_of({0x00, 0x07, 0x10, 0x69});
    const auto omitted_decoded = proto::decode_in_band_channel_open_request(omitted);
    ASSERT_TRUE(omitted_decoded.has_value());
    EXPECT_EQ(omitted_decoded.value().priority, 0);
    EXPECT_EQ(omitted_decoded.value().service.value, 105);
    const auto extension = proto::decode_in_band_channel_open_request(with_extension(omitted));
    ASSERT_TRUE(extension.has_value());
    EXPECT_EQ(extension.value().service.value, 105);
    // A known tag with an uninterpretable value (priority as length-delimited)
    // would be silently read as "omitted" by partial parsing: malformed.
    const auto wire_type =
        proto::decode_in_band_channel_open_request(bytes_of({0x00, 0x07, 0x0A, 0x01, 0x00, 0x10, 0x69}));
    ASSERT_FALSE(wire_type.has_value());
    EXPECT_EQ(wire_type.error().code(), aa::ErrorCode::protocol_malformed_message);
}
