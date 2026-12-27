// SPDX-License-Identifier: GPL-3.0-or-later
#include "../../src/protocol/aasdk_adapter/MediaConfiguration.hpp"

#include <aap_protobuf/service/control/message/ServiceDiscoveryResponse.pb.h>
#include <aap_protobuf/service/sensorsource/message/SensorType.pb.h>

#include <gtest/gtest.h>

namespace {
namespace proto = aa::protocol;
namespace adapter = proto::aasdk_adapter;
namespace sensor = aap_protobuf::service::sensorsource::message;

TEST(ControlMessages, MicrophoneSourceDescriptorAcceptsPinnedPcmConfiguration) {
    aap_protobuf::service::control::message::ServiceDiscoveryResponse wire;
    auto* entry = wire.add_channels();
    entry->set_id(106);
    auto* source = entry->mutable_media_source_service();
    source->set_available_type(aap_protobuf::service::media::shared::message::MEDIA_CODEC_AUDIO_PCM);
    source->set_available_while_in_call(false);
    auto* audio = source->mutable_audio_config();
    audio->set_sampling_rate(16000);
    audio->set_number_of_bits(16);
    audio->set_number_of_channels(1);
    const auto body = wire.SerializeAsString();
    std::vector<std::byte> payload{std::byte{0}, std::byte{6}};
    for (const char byte : body) { payload.push_back(static_cast<std::byte>(byte)); }
    const auto decoded = proto::decode_service_discovery_response(payload);
    ASSERT_TRUE(decoded);
    ASSERT_EQ(decoded.value().services.size(), 1u);
    EXPECT_EQ(decoded.value().services.front().role, proto::ChannelRole::microphone);
    const auto encoded = proto::encode(decoded.value());
    ASSERT_TRUE(encoded);
    EXPECT_EQ(encoded.value(), payload);
}

TEST(ControlMessages, NightModeSensorConfigurationRoundTripsThroughPinnedFields) {
    const proto::ServiceDescriptor descriptor{proto::ServiceKey{105}, proto::ChannelRole::sensors,
        proto::SensorConfiguration{{proto::SensorKind::night_mode}}};
    ASSERT_TRUE(proto::validate_service(descriptor));
    aap_protobuf::service::Service wire;
    wire.set_id(105);
    ASSERT_TRUE(adapter::put_configuration(wire, descriptor));
    ASSERT_TRUE(wire.has_sensor_source_service());
    ASSERT_EQ(wire.sensor_source_service().sensors_size(), 1);
    EXPECT_EQ(wire.sensor_source_service().sensors(0).sensor_type(), sensor::SENSOR_NIGHT_MODE);
    const auto decoded = adapter::read_configuration(wire, proto::ChannelRole::sensors);
    ASSERT_TRUE(decoded);
    EXPECT_EQ(decoded.value(), descriptor.configuration);

    const proto::ServiceDiscoveryResponse original{{descriptor}};
    const auto encoded = proto::encode(original);
    ASSERT_TRUE(encoded);
    const auto response = proto::decode_service_discovery_response(encoded.value());
    ASSERT_TRUE(response);
    EXPECT_EQ(response.value(), original);
}

TEST(ControlMessages, LocationFollowsNightModeOnTheSameSensorService) {
    const proto::ServiceDescriptor descriptor{proto::ServiceKey{105}, proto::ChannelRole::sensors,
        proto::SensorConfiguration{{proto::SensorKind::night_mode, proto::SensorKind::location}}};
    const proto::ServiceDiscoveryResponse offer{{descriptor}};
    const auto encoded = proto::encode(offer);
    ASSERT_TRUE(encoded);
    aap_protobuf::service::control::message::ServiceDiscoveryResponse wire;
    ASSERT_TRUE(wire.ParseFromArray(encoded.value().data() + 2, static_cast<int>(encoded.value().size() - 2)));
    const auto& service = wire.channels(0).sensor_source_service();
    ASSERT_EQ(service.sensors_size(), 2);
    EXPECT_EQ(service.sensors(1).sensor_type(), sensor::SENSOR_LOCATION);
    const auto decoded = proto::decode_service_discovery_response(encoded.value());
    ASSERT_TRUE(decoded);
    EXPECT_EQ(decoded.value(), offer);
}

namespace {
using Kinds = std::vector<proto::SensorKind>;
// A service list with video, input and sensors; the touchscreen is optional.
proto::ServiceDiscoveryResponse car(Kinds kinds, std::optional<proto::TouchscreenSize> touchscreen) {
    return {{{proto::ServiceKey{99}, proto::ChannelRole::video,
              proto::VideoConfiguration{{{1920, 1080, 60}, {1280, 720, 30}}}},
             {proto::ServiceKey{104}, proto::ChannelRole::input, proto::ButtonConfiguration{{85}, touchscreen}},
             {proto::ServiceKey{105}, proto::ChannelRole::sensors, proto::SensorConfiguration{std::move(kinds)}}}};
}
} // namespace

TEST(ControlMessages, DrivingStatusSitsBetweenNightModeAndLocationBesideATouchscreen) {
    using K = proto::SensorKind;
    const proto::TouchscreenSize size{1920, 1080};
    for (const auto& kinds : {Kinds{K::night_mode, K::driving_status},
                              Kinds{K::night_mode, K::driving_status, K::location}}) {
        const auto offer = car(kinds, size);
        const auto encoded = proto::encode(offer);
        ASSERT_TRUE(encoded);
        aap_protobuf::service::control::message::ServiceDiscoveryResponse wire;
        ASSERT_TRUE(wire.ParseFromArray(encoded.value().data() + 2, static_cast<int>(encoded.value().size() - 2)));
        ASSERT_EQ(wire.channels(1).input_source_service().touchscreen_size(), 1);
        EXPECT_EQ(wire.channels(1).input_source_service().touchscreen(0).width(), 1920);
        EXPECT_EQ(wire.channels(1).input_source_service().touchscreen(0).height(), 1080);
        EXPECT_EQ(wire.channels(2).sensor_source_service().sensors(1).sensor_type(),
                  sensor::SENSOR_DRIVING_STATUS_DATA);
        const auto decoded = proto::decode_service_discovery_response(encoded.value());
        ASSERT_TRUE(decoded);
        EXPECT_EQ(decoded.value(), offer);
    }
    for (const auto& kinds : {Kinds{K::driving_status}, Kinds{K::driving_status, K::night_mode},
                              Kinds{K::night_mode, K::location, K::driving_status},
                              Kinds{K::night_mode, K::driving_status, K::driving_status}}) {
        EXPECT_FALSE(proto::encode(car(kinds, size)));
    }
}

// #431: Android Auto crashes when it opens a keyboard with driving status but
// no touchscreen. No list like that can be encoded or decoded.
TEST(MessageReject, DrivingStatusWithoutATouchscreenOfTheFirstProfileIsRefused) {
    using K = proto::SensorKind;
    const Kinds with_status{K::night_mode, K::driving_status};
    std::vector<proto::ServiceDiscoveryResponse> bad{
        car(with_status, std::nullopt),
        car(with_status, proto::TouchscreenSize{1280, 720}), // the second profile
        car(with_status, proto::TouchscreenSize{0, 0}),
        car({K::night_mode}, proto::TouchscreenSize{1920, 1200})};
    auto no_input = car(with_status, std::nullopt);
    no_input.services.erase(no_input.services.begin() + 1);
    bad.push_back(std::move(no_input));
    for (const auto& list : bad) { EXPECT_FALSE(proto::encode(list)); }
    ASSERT_TRUE(proto::encode(car({K::night_mode}, std::nullopt)));

    const auto good = proto::encode(car(with_status, proto::TouchscreenSize{1920, 1080}));
    ASSERT_TRUE(good);
    aap_protobuf::service::control::message::ServiceDiscoveryResponse wire;
    ASSERT_TRUE(wire.ParseFromArray(good.value().data() + 2, static_cast<int>(good.value().size() - 2)));
    wire.mutable_channels(1)->mutable_input_source_service()->clear_touchscreen();
    std::vector<std::byte> payload{std::byte{0}, std::byte{6}};
    for (const char byte : wire.SerializeAsString()) { payload.push_back(static_cast<std::byte>(byte)); }
    EXPECT_FALSE(proto::decode_service_discovery_response(payload));
}

TEST(MessageReject, SensorConfigurationRejectsEmptyUnknownDuplicateAndWrongAlternative) {
    for (const proto::ServiceConfiguration& configuration : {
        proto::ServiceConfiguration{proto::SensorConfiguration{}},
        proto::ServiceConfiguration{proto::SensorConfiguration{{static_cast<proto::SensorKind>(13)}}},
        proto::ServiceConfiguration{proto::SensorConfiguration{{proto::SensorKind::night_mode,
                                                              proto::SensorKind::night_mode}}},
        proto::ServiceConfiguration{proto::ButtonConfiguration{{85}}}}) {
        const proto::ServiceDescriptor descriptor{proto::ServiceKey{105}, proto::ChannelRole::sensors,
                                                  configuration};
        EXPECT_FALSE(proto::validate_service(descriptor));
        EXPECT_FALSE(proto::encode(proto::ServiceDiscoveryResponse{{descriptor}}));
    }
}

TEST(MessageReject, SensorConfigurationRejectsUnqualifiedPinnedSensorAndUnknownWireEnum) {
    aap_protobuf::service::Service wire;
    wire.set_id(105);
    auto* source = wire.mutable_sensor_source_service();
    EXPECT_FALSE(adapter::read_configuration(wire, proto::ChannelRole::sensors));
    auto* item = source->add_sensors();
    item->set_sensor_type(sensor::SENSOR_SPEED);
    const auto unqualified = adapter::read_configuration(wire, proto::ChannelRole::sensors);
    EXPECT_FALSE(unqualified && proto::validate_service({proto::ServiceKey{105}, proto::ChannelRole::sensors,
                                                         unqualified.value()}));
    ASSERT_TRUE(item->ParsePartialFromString(std::string{"\x08\x7f", 2}));
    EXPECT_FALSE(adapter::read_configuration(wire, proto::ChannelRole::sensors));
}
} // namespace
