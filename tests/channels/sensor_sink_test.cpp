// SPDX-License-Identifier: GPL-3.0-or-later
#include <aa/channels/Negotiator.hpp>
#include <aa/channels/SensorSink.hpp>

#include "../../tools/test_sensor_log.hpp"

#include <aap_protobuf/service/control/message/ServiceDiscoveryResponse.pb.h>
#include <aap_protobuf/service/sensorsource/message/SensorBatch.pb.h>
#include <aap_protobuf/service/sensorsource/message/SensorRequest.pb.h>
#include <aap_protobuf/service/sensorsource/message/SensorResponse.pb.h>

#include <gtest/gtest.h>

namespace {
namespace proto = aa::protocol;
namespace sensor = aap_protobuf::service::sensorsource::message;

std::vector<std::byte> request(sensor::SensorType type, std::int64_t period = 0) {
    sensor::SensorRequest wire;
    wire.set_type(type);
    wire.set_min_update_period(period);
    const auto body = wire.SerializeAsString();
    std::vector<std::byte> payload{std::byte{0x80}, std::byte{0x01}};
    for (const char byte : body) { payload.push_back(static_cast<std::byte>(byte)); }
    return payload;
}

class SensorWire : public ::testing::Test {
protected:
    std::vector<std::vector<std::byte>> sent;
    aa::channels::SensorSink sink{aa::input::CapabilityDescriptor::bench_defaults(),
        [this](std::vector<std::byte> payload) -> aa::core::Result<void> {
            sent.push_back(std::move(payload));
            return {};
        }};

    aa::core::Result<void> submit(const std::vector<std::byte>& payload) {
        return sink.on_message({{proto::ChannelRole::sensors, 1, {}}, payload});
    }

    void expect_response(bool accepted) {
        ASSERT_FALSE(sent.empty());
        ASSERT_GE(sent.front().size(), 2u);
        EXPECT_EQ(sent.front()[0], std::byte{0x80});
        EXPECT_EQ(sent.front()[1], std::byte{0x02});
        sensor::SensorResponse response;
        ASSERT_TRUE(response.ParseFromArray(sent.front().data() + 2,
                                            static_cast<int>(sent.front().size() - 2)));
        EXPECT_EQ(response.status(), accepted ? aap_protobuf::shared::STATUS_SUCCESS
                                             : aap_protobuf::shared::STATUS_INVALID_SENSOR);
    }

    void expect_batch(std::size_t index, bool night) {
        ASSERT_LT(index, sent.size());
        const auto& payload = sent[index];
        ASSERT_GE(payload.size(), 2u);
        EXPECT_EQ(payload[0], std::byte{0x80});
        EXPECT_EQ(payload[1], std::byte{0x03});
        sensor::SensorBatch batch;
        ASSERT_TRUE(batch.ParseFromArray(payload.data() + 2, static_cast<int>(payload.size() - 2)));
        ASSERT_EQ(batch.night_mode_data_size(), 1);
        EXPECT_TRUE(batch.night_mode_data(0).has_night_mode());
        EXPECT_EQ(batch.night_mode_data(0).night_mode(), night);
        std::vector<const google::protobuf::FieldDescriptor*> fields;
        batch.GetReflection()->ListFields(batch, &fields);
        ASSERT_EQ(fields.size(), 1u);
        EXPECT_EQ(fields.front()->number(), 10);
    }
};

TEST_F(SensorWire, NightModeRequestAnswersSuccessThenOneCurrentManualStateBatch) {
    ASSERT_TRUE(submit(request(sensor::SENSOR_NIGHT_MODE, 1000)));
    ASSERT_EQ(sent.size(), 2u);
    expect_response(true);
    expect_batch(1, false);
}

TEST_F(SensorWire, LocationRequiresOfferAndSubscriptionAndCoalescesFreshFixes) {
    aa::core::Location fix{10000, -123456789, 1234567890, 1234, 0, 359999999, -120};
    EXPECT_FALSE(sink.offer_location(false));
    EXPECT_FALSE(sink.offer_location(true));
    ASSERT_TRUE(submit(request(sensor::SENSOR_LOCATION)));
    expect_response(false);
    sent.clear();
    sink.link_reset();
    ASSERT_TRUE(sink.offer_location(true));
    ASSERT_TRUE(sink.poll_location(fix, 10000));
    EXPECT_TRUE(sent.empty());
    ASSERT_TRUE(submit(request(sensor::SENSOR_LOCATION, 1000)));
    expect_response(true);
    ASSERT_TRUE(sink.poll_location(fix, 10000).value());
    ASSERT_EQ(sent.size(), 2U);
    sensor::SensorBatch batch;
    ASSERT_TRUE(batch.ParseFromArray(sent.back().data() + 2, static_cast<int>(sent.back().size() - 2)));
    ASSERT_EQ(batch.location_data_size(), 1);
    const auto& data = batch.location_data(0);
    EXPECT_EQ(data.latitude_e7(), fix.latitude_e7);
    EXPECT_EQ(data.longitude_e7(), fix.longitude_e7);
    EXPECT_EQ(data.accuracy_e3(), fix.accuracy_mm);
    EXPECT_TRUE(data.has_speed_e3());
    EXPECT_EQ(data.speed_e3(), 0);
    EXPECT_EQ(data.bearing_e6(), 359999999);
    EXPECT_EQ(data.altitude_e2(), -120);
    ASSERT_TRUE(sink.poll_location(fix, 11000));
    fix = {11001, 10, 20, 300};
    EXPECT_FALSE(sink.poll_location(fix, 11001).value());
    ASSERT_EQ(sent.size(), 3U);
    ASSERT_TRUE(batch.ParseFromArray(sent.back().data() + 2, static_cast<int>(sent.back().size() - 2)));
    EXPECT_FALSE(batch.location_data(0).has_speed_e3());
    EXPECT_FALSE(batch.location_data(0).has_bearing_e6());
    EXPECT_FALSE(batch.location_data(0).has_altitude_e2());
    fix.monotonic_ms++;
    ASSERT_TRUE(sink.poll_location(fix, 11002));
    ASSERT_TRUE(sink.poll_location(fix, 16002));
    sink.link_reset();
    ASSERT_TRUE(sink.poll_location(aa::core::Location{17000, 10, 20, 300}, 17000));
    EXPECT_EQ(sent.size(), 3U);
}

TEST_F(SensorWire, TestOnlyDrivingStatusAnswersWithOneBatchOnEachRequest) {
    ASSERT_TRUE(submit(request(sensor::SENSOR_DRIVING_STATUS_DATA)));
    ASSERT_EQ(sent.size(), 1U);
    expect_response(false);
    for (const int status : {0, 31}) {
        sink.test_only_driving_status(status);
        sink.link_reset();
        sent.clear();
        ASSERT_TRUE(submit(request(sensor::SENSOR_DRIVING_STATUS_DATA)));
        ASSERT_EQ(sent.size(), 2U);
        expect_response(true);
        sensor::SensorBatch batch;
        ASSERT_TRUE(batch.ParseFromArray(sent[1].data() + 2, static_cast<int>(sent[1].size() - 2)));
        ASSERT_EQ(batch.driving_status_data_size(), 1);
        EXPECT_TRUE(batch.driving_status_data(0).has_status()); // zero goes on the wire
        EXPECT_EQ(batch.driving_status_data(0).status(), status);
        EXPECT_NE(aa::tools::test_sensor_sent_json(sent[1]).find("\"type\":13,\"status\":" + std::to_string(status)),
                  std::string::npos);
    }
}

TEST_F(SensorWire, TestSensorLogReportsRequestsAndSpeedWithoutPositions) {
    std::vector<std::string> lines;
    aa::tools::TestSensorLog log{sink, [&](const std::string& line) { lines.push_back(line); }};
    ASSERT_TRUE(sink.offer_location(true));
    const auto wire = request(sensor::SENSOR_LOCATION, 1000);
    ASSERT_TRUE(log.on_message({{proto::ChannelRole::sensors, 1, {}}, wire}));
    ASSERT_EQ(lines.size(), 1U);
    EXPECT_EQ(lines[0], "{\"event\":\"test_sensor_request\",\"type\":1,\"period_ms\":1000}");
    EXPECT_EQ(aa::tools::test_sensor_sent_json(sent.back()),
              "{\"event\":\"test_sensor_response\",\"accepted\":true}");
    const aa::core::Location fix{10000, 123456789, -987654321, 5000, 15000};
    ASSERT_TRUE(sink.poll_location(fix, 10000));
    EXPECT_EQ(aa::tools::test_sensor_sent_json(sent.back()),
              "{\"event\":\"test_sensor_batch\",\"type\":1,\"speed_e3\":15000}");
    ASSERT_TRUE(sink.poll_location(aa::core::Location{11000, 1, 2, 3}, 11000));
    EXPECT_EQ(aa::tools::test_sensor_sent_json(sent.back()),
              "{\"event\":\"test_sensor_batch\",\"type\":1,\"speed_e3\":null}");
}

TEST_F(SensorWire, EveryOtherPinnedSensorAnswersInvalidSensorWithoutBatch) {
    for (int type = 1; type <= 22; ++type) {
        if (type == 10) { continue; }
        sent.clear();
        ASSERT_TRUE(submit(request(static_cast<sensor::SensorType>(type))));
        ASSERT_EQ(sent.size(), 1u) << type;
        expect_response(false);
    }
}

TEST_F(SensorWire, UnknownSensorAnswersInvalidSensorWithoutBatch) {
    const std::vector<std::byte> payload{std::byte{0x80}, std::byte{0x01}, std::byte{0x08},
        std::byte{0x7f}, std::byte{0x10}, std::byte{0x00}};
    ASSERT_TRUE(submit(payload));
    ASSERT_EQ(sent.size(), 1u);
    expect_response(false);
}

TEST_F(SensorWire, ToggleBeforeTheRequestIsStoredAndTheRequestUsesIt) {
    // #221 review P2-1: nothing leaves before the phone asked for night mode.
    const auto stored = sink.set_night_mode(true);
    ASSERT_TRUE(stored);
    EXPECT_FALSE(stored.value());
    EXPECT_TRUE(sent.empty());
    EXPECT_FALSE(sink.night_mode_requested());
    ASSERT_TRUE(submit(request(sensor::SENSOR_NIGHT_MODE)));
    ASSERT_EQ(sent.size(), 2u);
    expect_response(true);
    expect_batch(1, true);
    EXPECT_TRUE(sink.night_mode_requested());
    sent.clear();
    const auto live = sink.set_night_mode(false);
    ASSERT_TRUE(live);
    EXPECT_TRUE(live.value());
    ASSERT_EQ(sent.size(), 1u);
    expect_batch(0, false);
}

TEST_F(SensorWire, LinkResetHoldsLiveSendsUntilTheNextRequest) {
    ASSERT_TRUE(submit(request(sensor::SENSOR_NIGHT_MODE)));
    sent.clear();
    sink.link_reset();
    EXPECT_FALSE(sink.night_mode_requested());
    const auto stored = sink.set_night_mode(true);
    ASSERT_TRUE(stored);
    EXPECT_FALSE(stored.value());
    EXPECT_TRUE(sent.empty());
    ASSERT_TRUE(submit(request(sensor::SENSOR_NIGHT_MODE)));
    ASSERT_EQ(sent.size(), 2u);
    expect_batch(1, true);
}

TEST_F(SensorWire, RejectedOtherSensorRequestDoesNotEnableLiveSends) {
    ASSERT_TRUE(submit(request(sensor::SENSOR_LOCATION)));
    sent.clear();
    const auto stored = sink.set_night_mode(true);
    ASSERT_TRUE(stored);
    EXPECT_FALSE(stored.value());
    EXPECT_TRUE(sent.empty());
}

TEST_F(SensorWire, PresetSendsNothingAndIsTheFirstReportAfterTheRequest) {
    // Session start (#221): the stored day/night choice answers the phone's
    // night-mode request without any unsolicited batch before it.
    sink.preset_night_mode(true);
    EXPECT_TRUE(sent.empty());
    EXPECT_TRUE(sink.night_mode());
    ASSERT_TRUE(submit(request(sensor::SENSOR_NIGHT_MODE, 1000)));
    ASSERT_EQ(sent.size(), 2u);
    expect_response(true);
    expect_batch(1, true);
}

TEST_F(SensorWire, LiveToggleSendsOneNightModeBatchPerChange) {
    // Live day/night (#221, A26 spike): one batch per change, each carrying
    // only NightModeData (field 10), alternating as the consumer asks.
    ASSERT_TRUE(submit(request(sensor::SENSOR_NIGHT_MODE)));
    sent.clear();
    const bool sequence[] = {true, false, true, true, false};
    for (const bool night : sequence) {
        const auto toggled = sink.set_night_mode(night);
        ASSERT_TRUE(toggled);
        EXPECT_TRUE(toggled.value());
    }
    ASSERT_EQ(sent.size(), std::size(sequence));
    for (std::size_t i = 0; i < std::size(sequence); ++i) { expect_batch(i, sequence[i]); }
}

TEST_F(SensorWire, FailedLiveSendKeepsTheValueForTheNextRequest) {
    std::vector<std::vector<std::byte>> delivered;
    bool link_up = true;
    aa::channels::SensorSink sink{aa::input::CapabilityDescriptor::bench_defaults(),
        [&](std::vector<std::byte> payload) -> aa::core::Result<void> {
            if (!link_up) return aa::Error{aa::ErrorCode::transport_io};
            delivered.push_back(std::move(payload));
            return {};
        }};
    const auto payload = request(sensor::SENSOR_NIGHT_MODE);
    ASSERT_TRUE(sink.on_message({{proto::ChannelRole::sensors, 1, {}}, payload}));
    delivered.clear();
    link_up = false;
    const auto failed = sink.set_night_mode(true);
    ASSERT_FALSE(failed);
    EXPECT_EQ(failed.error().code(), aa::ErrorCode::transport_io);
    EXPECT_TRUE(sink.night_mode());
    link_up = true;
    ASSERT_TRUE(sink.on_message({{proto::ChannelRole::sensors, 1, {}}, payload}));
    ASSERT_EQ(delivered.size(), 2u);
    sent = delivered;
    expect_batch(1, true);
}

TEST_F(SensorWire, MalformedRequestsAndWrongRoleEmitNothing) {
    const std::vector<std::vector<std::byte>> malformed{
        {}, {std::byte{0x80}},
        {std::byte{0x80}, std::byte{0x01}, std::byte{0x08}, std::byte{0x0a}},
        {std::byte{0x80}, std::byte{0x01}, std::byte{0x10}, std::byte{0x00}},
        request(sensor::SENSOR_NIGHT_MODE, -1)};
    for (const auto& payload : malformed) { EXPECT_FALSE(submit(payload)); }
    const auto payload = request(sensor::SENSOR_NIGHT_MODE);
    EXPECT_FALSE(sink.on_message({{proto::ChannelRole::input, 1, {}}, payload}));
    EXPECT_TRUE(sent.empty());
}

TEST_F(SensorWire, UnclaimedIdsAreCountedWithoutReplyOrBodyParsing) {
    for (const auto id : {0x8002, 0x8004, 0x1234}) {
        const std::vector<std::byte> payload{static_cast<std::byte>(id >> 8),
            static_cast<std::byte>(id & 0xff), std::byte{0xff}};
        EXPECT_TRUE(submit(payload));
    }
    EXPECT_EQ(sink.unhandled(), 3u);
    EXPECT_TRUE(sent.empty());
}

TEST_F(SensorWire, SendFailuresPropagateWithoutSendingBatchAfterFailedResponse) {
    unsigned attempts = 0;
    aa::channels::SensorSink sink{aa::input::CapabilityDescriptor::bench_defaults(),
        [&attempts](const std::vector<std::byte>&) -> aa::core::Result<void> {
            ++attempts;
            return aa::Error{aa::ErrorCode::transport_io};
        }};
    const auto payload = request(sensor::SENSOR_NIGHT_MODE);
    const auto received = sink.on_message({{proto::ChannelRole::sensors, 1, {}}, payload});
    ASSERT_FALSE(received);
    EXPECT_EQ(received.error().code(), aa::ErrorCode::transport_io);
    EXPECT_EQ(attempts, 1u);
    // The failed request never reached the phone: a toggle is only stored.
    const auto toggle = sink.set_night_mode(true);
    ASSERT_TRUE(toggle);
    EXPECT_FALSE(toggle.value());
    EXPECT_EQ(attempts, 1u);
}

TEST_F(SensorWire, NegotiatedDynamicSensorIdRoutesOnlyAfterOpenAndIsReset) {
    aa::channels::ServiceRegistry registry;
    ASSERT_TRUE(registry.register_sink(proto::ChannelRole::sensors, sink));
    auto support = aa::channels::SupportConfiguration::create({
        {proto::ServiceKey{105}, proto::ChannelRole::sensors,
         proto::SensorConfiguration{{proto::SensorKind::night_mode}}}});
    ASSERT_TRUE(support);
    aa::channels::Negotiator negotiator{std::move(support).value(), registry};
    ASSERT_EQ(negotiator.start().services.size(), 1u);
    const auto payload = request(sensor::SENSOR_NIGHT_MODE);
    EXPECT_FALSE(negotiator.dispatch({105, 1, {}, payload}));
    ASSERT_TRUE(negotiator.open({1, proto::ServiceKey{105}}));
    ASSERT_TRUE(negotiator.dispatch({105, 1, {}, payload}));
    ASSERT_EQ(sent.size(), 2u);
    negotiator.reset();
    EXPECT_FALSE(negotiator.dispatch({105, 1, {}, payload}));
}
} // namespace
