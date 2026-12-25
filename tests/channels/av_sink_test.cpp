// SPDX-License-Identifier: GPL-3.0-or-later
#include <aa/channels/AvSink.hpp>
#include <aa/ipc/VideoSocket.hpp>
#include <aa/transport/Frames.hpp>

#include <gtest/gtest.h>

#include <array>

namespace {
namespace p = aa::protocol;
using Bytes = std::vector<std::byte>;

p::ServiceDescriptor audio(p::ChannelRole role = p::ChannelRole::media_audio) {
    return {p::ServiceKey{5}, role, p::AudioConfiguration{{{48000, 16, 2}}}};
}
p::ServiceDescriptor video() {
    return {p::ServiceKey{6}, p::ChannelRole::video,
            p::VideoConfiguration{{{1280, 720, 30}, {800, 480, 30}}}};
}
Bytes data(std::size_t size = 4) {
    Bytes bytes(10 + size, std::byte{0x55});
    bytes[0] = bytes[1] = std::byte{0};
    return bytes;
}
Bytes config(std::size_t size = 3) {
    Bytes bytes(2 + size, std::byte{0x67});
    bytes[0] = std::byte{0};
    bytes[1] = std::byte{1};
    return bytes;
}
struct Raw final : p::MessageSink {
    std::vector<Bytes> received;
    p::MessageHeader header{};
    bool fail{};
    aa::core::Result<void> on_message(const p::MessageView& message) override {
        if (fail) { return aa::Error{aa::ErrorCode::ipc_queue_full}; }
        header = message.header;
        received.emplace_back(message.payload.begin(), message.payload.end());
        return {};
    }
};
struct DeliveryRecorder final {
    std::vector<aa::channels::AvDeliveryId> ids;
    std::vector<Bytes> bodies;
    std::vector<p::MessageHeader> headers;
    std::vector<std::pair<p::ChannelRole, std::uint64_t>> invalidations;
    aa::core::Result<void> submission;

    aa::channels::DeferredAvDelivery callbacks() {
        return {
            [this](const p::MessageView& message, aa::channels::AvDeliveryId id) -> aa::core::Result<void> {
                ids.push_back(id);
                bodies.emplace_back(message.payload.begin(), message.payload.end());
                headers.push_back(message.header);
                return submission;
            },
            [this](p::ChannelRole role, std::uint64_t generation) {
                invalidations.emplace_back(role, generation);
            }};
    }
};
class AvSinkWire : public ::testing::Test {
protected:
    Raw raw;
    std::vector<Bytes> sent;
    bool fail_send{};
    aa::channels::AvSink::Send send = [this](Bytes bytes) -> aa::core::Result<void> {
        if (fail_send) { return aa::Error{aa::ErrorCode::transport_io}; }
        sent.push_back(std::move(bytes));
        return {};
    };
    aa::channels::AvSink sink{audio(), raw, send};
    DeliveryRecorder delivery;
    aa::channels::AvSink deferred{audio(), delivery.callbacks(), send};
    aa::core::Result<void> submit(const Bytes& bytes) {
        return sink.on_message({{p::ChannelRole::media_audio, 42, aa::core::Nanoseconds{123}}, bytes});
    }
    void setup() { ASSERT_TRUE(submit(p::encode(p::AvSinkSetup{p::AvSinkCodec::pcm}).value())); }
    void start(std::int32_t id = -7) { ASSERT_TRUE(submit(p::encode(p::AvSinkStart{id, 0}).value())); }
    aa::core::Result<void> submit_deferred(const Bytes& bytes) {
        return deferred.on_message({{p::ChannelRole::media_audio, 42, aa::core::Nanoseconds{123}}, bytes});
    }
    void start_deferred(std::int32_t id = -7) {
        ASSERT_TRUE(submit_deferred(p::encode(p::AvSinkSetup{p::AvSinkCodec::pcm}).value()));
        ASSERT_TRUE(submit_deferred(p::encode(p::AvSinkStart{id, 0}).value()));
    }
};

TEST_F(AvSinkWire, LiteralPcmSetupNeverReachesRawAndReadyIsExact) {
    ASSERT_TRUE(submit({std::byte{0x80}, std::byte{0}, std::byte{8}, std::byte{1}}));
    ASSERT_EQ(sent.size(), 1u);
    EXPECT_EQ(sent.front(), p::encode_av_sink_ready().value());
    EXPECT_TRUE(raw.received.empty());
    EXPECT_FALSE(sink.input_focus_allowed());
}

TEST_F(AvSinkWire, DataRequiresStartStripsTimestampAndPreservesLocalHeader) {
    EXPECT_FALSE(submit(data()));
    setup();
    EXPECT_FALSE(submit(data()));
    start();
    ASSERT_TRUE(submit(data()));
    ASSERT_EQ(raw.received.size(), 1u);
    EXPECT_EQ(raw.received[0], Bytes(4, std::byte{0x55}));
    EXPECT_EQ(raw.header.sequence, 42u);
    EXPECT_EQ(raw.header.timestamp, aa::core::Nanoseconds{123});
    EXPECT_EQ(sink.peer_timestamp(), 0x5555555555555555ULL);
    EXPECT_EQ(raw.header.peer_timestamp_us, 0x5555555555555555ULL);
    ASSERT_EQ(sent.size(), 2u);
    EXPECT_EQ(sent.back(), p::encode_av_sink_ack(-7).value());
}

TEST_F(AvSinkWire, WrongCodecIndexRoleAndMalformedControlsHaveNoCredit) {
    EXPECT_FALSE(submit(p::encode(p::AvSinkSetup{p::AvSinkCodec::h264}).value()));
    EXPECT_FALSE(submit(p::encode(p::AvSinkStart{1, 0}).value()));
    setup();
    EXPECT_FALSE(submit(p::encode(p::AvSinkStart{1, 1}).value()));
    EXPECT_FALSE(sink.on_message({{p::ChannelRole::system_audio, 0, {}}, data()}));
    EXPECT_FALSE(submit({std::byte{0x80}, std::byte{2}, std::byte{8}, std::byte{1}}));
    EXPECT_FALSE(submit({std::byte{0x80}, std::byte{4}}));
    EXPECT_EQ(sent.size(), 1u);
    EXPECT_TRUE(raw.received.empty());
}

TEST_F(AvSinkWire, DuplicateStartStopSetupAndResetClearStreamWithoutControlCredits) {
    ASSERT_TRUE(submit(p::encode(p::AvSinkStop{}).value()));
    EXPECT_FALSE(submit(p::encode(p::AvSinkStart{0, 0}).value()));
    setup(); start(0); start(0);
    ASSERT_TRUE(submit(data()));
    EXPECT_EQ(sent.back(), p::encode_av_sink_ack(0).value());
    for (int i = 0; i < 2; ++i) { ASSERT_TRUE(submit(p::encode(p::AvSinkStop{}).value())); }
    EXPECT_FALSE(submit(data()));
    start(-2147483647 - 1);
    ASSERT_TRUE(submit(data()));
    EXPECT_EQ(sent.back(), p::encode_av_sink_ack(-2147483647 - 1).value());
    setup();
    EXPECT_FALSE(submit(data()));
    EXPECT_FALSE(sink.peer_timestamp());
    sink.reset();
    EXPECT_FALSE(submit(p::encode(p::AvSinkStart{1, 0}).value()));
    EXPECT_FALSE(sink.peer_timestamp());
    EXPECT_EQ(sent.size(), 4u);
}

TEST_F(AvSinkWire, PcmAlignmentAndConfigPolicy) {
    setup();
    EXPECT_FALSE(submit(config()));
    ASSERT_TRUE(submit(config(0)));
    EXPECT_FALSE(submit(config(0)));
    EXPECT_EQ(sent.size(), 1u);
    start();
    EXPECT_EQ(sent.back(), p::encode_av_sink_ack(-7).value());
    EXPECT_TRUE(raw.received.empty());
    EXPECT_FALSE(submit(data(3)));
    EXPECT_FALSE(submit(data(0)));
    EXPECT_FALSE(submit(config()));
    ASSERT_TRUE(submit(config(0)));
    ASSERT_TRUE(submit(data()));
    EXPECT_EQ(sent.size(), 4u);
    EXPECT_EQ(raw.received.size(), 1u);
}

TEST_F(AvSinkWire, DownstreamAndAckFailuresPropagateWithoutImplicitRedelivery) {
    fail_send = true;
    EXPECT_FALSE(submit(p::encode(p::AvSinkSetup{p::AvSinkCodec::pcm}).value()));
    EXPECT_FALSE(submit(p::encode(p::AvSinkStart{1, 0}).value()));
    fail_send = false;
    setup(); start();
    raw.fail = true;
    auto rejected = submit(data());
    ASSERT_FALSE(rejected);
    EXPECT_EQ(rejected.error().code(), aa::ErrorCode::ipc_queue_full);
    EXPECT_EQ(sent.size(), 1u);
    raw.fail = false; fail_send = true;
    rejected = submit(data());
    ASSERT_FALSE(rejected);
    EXPECT_EQ(rejected.error().code(), aa::ErrorCode::transport_io);
    EXPECT_EQ(raw.received.size(), 1u);
    fail_send = false;
    start();
    EXPECT_EQ(raw.received.size(), 1u);
    EXPECT_EQ(sent.size(), 1u);
}

TEST_F(AvSinkWire, AudioRolesMaintainIndependentSessionCredits) {
    setup(); start(-9);
    for (const auto role : {p::ChannelRole::guidance_audio, p::ChannelRole::system_audio,
                            p::ChannelRole::speech_audio}) {
        aa::channels::AvSink other{audio(role), raw, send};
        const auto call = [&](const Bytes& bytes) { return other.on_message({{role, 0, {}}, bytes}); };
        ASSERT_TRUE(call(p::encode(p::AvSinkSetup{p::AvSinkCodec::pcm}).value()));
        ASSERT_TRUE(call(p::encode(p::AvSinkStart{17, 0}).value()));
        ASSERT_TRUE(call(data()));
        EXPECT_EQ(sent.back(), p::encode_av_sink_ack(17).value());
        other.reset();
        ASSERT_TRUE(submit(data()));
        EXPECT_EQ(sent.back(), p::encode_av_sink_ack(-9).value());
    }
}

TEST_F(AvSinkWire, DescriptorMustActuallyHaveMatchingProfiles) {
    for (const auto& descriptor : {
            p::ServiceDescriptor{p::ServiceKey{5}, p::ChannelRole::media_audio, p::AudioConfiguration{}},
            p::ServiceDescriptor{p::ServiceKey{5}, p::ChannelRole::media_audio, p::VideoConfiguration{{{1280,720,30}}}},
            p::ServiceDescriptor{p::ServiceKey{6}, p::ChannelRole::video, p::VideoConfiguration{}}}) {
        aa::channels::AvSink invalid{descriptor, raw, send};
        const auto codec = descriptor.role == p::ChannelRole::video ? p::AvSinkCodec::h264 : p::AvSinkCodec::pcm;
        EXPECT_FALSE(invalid.on_message({{descriptor.role, 0, {}}, p::encode(p::AvSinkSetup{codec}).value()}));
    }
    EXPECT_TRUE(sent.empty());
}

TEST_F(AvSinkWire, VideoStagingDuplicateStartAndNewSessionCacheRules) {
    aa::channels::AvSink v{video(), raw, send};
    const auto call = [&](const Bytes& bytes) { return v.on_message({{p::ChannelRole::video, 8, aa::core::Nanoseconds{321}}, bytes}); };
    ASSERT_TRUE(call(p::encode(p::AvSinkSetup{p::AvSinkCodec::h264}).value()));
    ASSERT_EQ(sent.size(), 2u);
    ASSERT_TRUE(call(config()));
    EXPECT_FALSE(call(config()));
    EXPECT_EQ(sent.size(), 2u);
    ASSERT_TRUE(call(p::encode(p::AvSinkStart{-1, 0}).value()));
    EXPECT_EQ(sent.back(), p::encode_av_sink_ack(-1).value());
    ASSERT_TRUE(call(p::encode(p::AvSinkStart{-1, 0}).value()));
    EXPECT_EQ(sent.size(), 3u);
    ASSERT_TRUE(call(data()));
    const Bytes combined{std::byte{0x67}, std::byte{0x67}, std::byte{0x67},
                         std::byte{0x55}, std::byte{0x55}, std::byte{0x55}, std::byte{0x55}};
    EXPECT_EQ(raw.received.back(), combined);
    EXPECT_EQ(raw.header.sequence, 8u);
    EXPECT_EQ(raw.header.timestamp, aa::core::Nanoseconds{321});
    EXPECT_EQ(raw.header.peer_timestamp_us, 0x5555555555555555ULL);
    ASSERT_TRUE(call(data()));
    EXPECT_EQ(raw.received.back().size(), 4u);
    ASSERT_TRUE(call(config()));
    ASSERT_TRUE(call(p::encode(p::AvSinkStart{2, 0}).value()));
    ASSERT_TRUE(call(data()));
    EXPECT_EQ(raw.received.back().size(), 4u);
    ASSERT_TRUE(call(config()));
    ASSERT_TRUE(call(p::encode(p::AvSinkStop{}).value()));
    ASSERT_TRUE(call(p::encode(p::AvSinkStart{3, 0}).value()));
    ASSERT_TRUE(call(data()));
    EXPECT_EQ(raw.received.back().size(), 4u);
}

TEST_F(AvSinkWire, VideoBoundsAreAppliedToCacheAndCombinedAccessUnit) {
    aa::channels::AvSink v{video(), raw, send};
    const auto call = [&](const Bytes& bytes) { return v.on_message({{p::ChannelRole::video, 0, {}}, bytes}); };
    ASSERT_TRUE(call(p::encode(p::AvSinkSetup{p::AvSinkCodec::h264}).value()));
    ASSERT_TRUE(call(p::encode(p::AvSinkStart{4, 0}).value()));
    EXPECT_FALSE(call(config(aa::ipc::kMaxAccessUnitBytes + 1)));
    ASSERT_TRUE(call(config(aa::transport::kMaxMessageBytes - 2)));
    EXPECT_FALSE(call(config()));
    EXPECT_FALSE(call(data(4)));
    EXPECT_TRUE(raw.received.empty());
    EXPECT_EQ(sent.size(), 3u);
}

TEST_F(AvSinkWire, StagedCreditAndHeadersAreClearedBySetupStopAndReset) {
    aa::channels::AvSink v{video(), raw, send};
    const auto call = [&](const Bytes& bytes) { return v.on_message({{p::ChannelRole::video, 0, {}}, bytes}); };
    EXPECT_FALSE(call(config()));
    for (int operation = 0; operation < 3; ++operation) {
        ASSERT_TRUE(call(p::encode(p::AvSinkSetup{p::AvSinkCodec::h264}).value()));
        ASSERT_TRUE(call(config()));
        if (operation == 0) {
            ASSERT_TRUE(call(p::encode(p::AvSinkSetup{p::AvSinkCodec::h264}).value()));
        } else if (operation == 1) {
            ASSERT_TRUE(call(p::encode(p::AvSinkStop{}).value()));
        } else {
            v.reset();
            EXPECT_FALSE(call(p::encode(p::AvSinkStart{8, 0}).value()));
            ASSERT_TRUE(call(p::encode(p::AvSinkSetup{p::AvSinkCodec::h264}).value()));
        }
        const auto before = sent.size();
        ASSERT_TRUE(call(p::encode(p::AvSinkStart{8, 0}).value()));
        EXPECT_EQ(sent.size(), before);
        ASSERT_TRUE(call(data()));
        EXPECT_EQ(raw.received.back().size(), 4u);
        EXPECT_EQ(sent.size(), before + 1);
    }
}

TEST_F(AvSinkWire, StagedAckFailureIsNotRetriedByDuplicateStartOrNewSession) {
    setup();
    ASSERT_TRUE(submit(config(0)));
    fail_send = true;
    const auto result = submit(p::encode(p::AvSinkStart{-17, 0}).value());
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code(), aa::ErrorCode::transport_io);
    fail_send = false;
    start(-17);
    start(20);
    EXPECT_EQ(sent.size(), 1u);
    EXPECT_TRUE(raw.received.empty());
    ASSERT_TRUE(submit(data()));
    EXPECT_EQ(sent.back(), p::encode_av_sink_ack(20).value());
}

TEST_F(AvSinkWire, VideoHeadersAreConsumedOnceOnRawOrAckFailureAndNativeDiscard) {
    aa::channels::AvSink v{video(), raw, send};
    const auto call = [&](const Bytes& bytes) { return v.on_message({{p::ChannelRole::video, 0, {}}, bytes}); };
    ASSERT_TRUE(call(p::encode(p::AvSinkSetup{p::AvSinkCodec::h264}).value()));
    ASSERT_TRUE(call(p::encode(p::AvSinkStart{6, 0}).value()));
    ASSERT_TRUE(call(config()));
    const auto before = sent.size();
    raw.fail = true;
    EXPECT_FALSE(call(data()));
    EXPECT_EQ(sent.size(), before);
    raw.fail = false;
    ASSERT_TRUE(call(data()));
    EXPECT_EQ(raw.received.back().size(), 4u);
    ASSERT_TRUE(call(config()));
    fail_send = true;
    EXPECT_FALSE(call(data()));
    EXPECT_EQ(raw.received.back().size(), 7u);
    fail_send = false;
    ASSERT_TRUE(call(data()));
    EXPECT_EQ(raw.received.back().size(), 4u);
    ASSERT_TRUE(call(config()));
    ASSERT_TRUE(call(p::encode(p::VideoFocusRequest{p::VideoFocusMode::native}).value()));
    const auto delivered = raw.received.size();
    ASSERT_TRUE(call(data()));
    EXPECT_EQ(raw.received.size(), delivered);
    ASSERT_TRUE(call(p::encode(p::VideoFocusRequest{p::VideoFocusMode::projected}).value()));
    ASSERT_TRUE(call(data()));
    EXPECT_EQ(raw.received.back().size(), 4u);
}

TEST_F(AvSinkWire, VideoSetupFocusSendFailureDoesNotPermitStart) {
    unsigned attempts = 0;
    aa::channels::AvSink v{video(), raw, [&](const Bytes&) -> aa::core::Result<void> {
        if (++attempts == 2) { return aa::Error{aa::ErrorCode::transport_io}; }
        return {};
    }};
    const auto call = [&](const Bytes& bytes) { return v.on_message({{p::ChannelRole::video, 0, {}}, bytes}); };
    EXPECT_FALSE(call(p::encode(p::AvSinkSetup{p::AvSinkCodec::h264}).value()));
    EXPECT_FALSE(v.input_focus_allowed());
    EXPECT_FALSE(call(p::encode(p::AvSinkStart{0, 0}).value()));
    EXPECT_FALSE(call(data()));
    EXPECT_EQ(attempts, 2u);
}

TEST_F(AvSinkWire, PcmAlignmentUsesConfiguredProfileAndMalformedDataHasNoCredit) {
    auto descriptor = audio();
    descriptor.configuration = p::AudioConfiguration{{{44100, 24, 3}}};
    aa::channels::AvSink pcm{descriptor, raw, send};
    const auto call = [&](const Bytes& bytes) { return pcm.on_message({{descriptor.role, 0, {}}, bytes}); };
    ASSERT_TRUE(call(p::encode(p::AvSinkSetup{p::AvSinkCodec::pcm}).value()));
    ASSERT_TRUE(call(p::encode(p::AvSinkStart{3, 0}).value()));
    for (std::size_t size = 0; size <= 10; ++size) {
        EXPECT_FALSE(call(Bytes(size, std::byte{0})));
    }
    EXPECT_FALSE(call(data(4)));
    EXPECT_FALSE(call(data(aa::transport::kMaxMessageBytes)));
    EXPECT_EQ(sent.size(), 1u);
    ASSERT_TRUE(call(data(9)));
    EXPECT_EQ(raw.received.back().size(), 9u);
    EXPECT_EQ(sent.back(), p::encode_av_sink_ack(3).value());
}

TEST_F(AvSinkWire, FocusTruthfullyRoutesVideoAndInputAndCreditsNativeDiscard) {
    aa::channels::AvSink v{video(), raw, send};
    const auto call = [&](const Bytes& bytes) { return v.on_message({{p::ChannelRole::video, 0, {}}, bytes}); };
    EXPECT_FALSE(call(p::encode(p::VideoFocusRequest{}).value()));
    EXPECT_FALSE(v.input_focus_allowed());
    setup();
    EXPECT_FALSE(submit(p::encode(p::VideoFocusRequest{}).value()));
    ASSERT_TRUE(call(p::encode(p::AvSinkSetup{p::AvSinkCodec::h264}).value()));
    EXPECT_TRUE(v.input_focus_allowed());
    EXPECT_EQ(sent.back(), p::encode(p::VideoFocusNotification{p::VideoFocusMode::projected, true}).value());
    ASSERT_TRUE(call(p::encode(p::AvSinkStart{4, 0}).value()));
    for (const auto mode : {p::VideoFocusMode::native, p::VideoFocusMode::native_transient,
                            p::VideoFocusMode::projected_no_input_focus, p::VideoFocusMode::projected}) {
        ASSERT_TRUE(call(p::encode(p::VideoFocusRequest{mode}).value()));
        EXPECT_EQ(v.input_focus_allowed(), mode == p::VideoFocusMode::projected);
        EXPECT_EQ(sent.back(), p::encode(p::VideoFocusNotification{mode, false}).value());
        ASSERT_TRUE(call(p::encode(p::VideoFocusRequest{}).value()));
        EXPECT_EQ(sent.back(), p::encode(p::VideoFocusNotification{mode, false}).value());
        const auto before = raw.received.size();
        ASSERT_TRUE(call(data()));
        const bool visible = mode == p::VideoFocusMode::projected || mode == p::VideoFocusMode::projected_no_input_focus;
        EXPECT_EQ(raw.received.size(), before + (visible ? 1u : 0u));
        EXPECT_EQ(sent.back(), p::encode_av_sink_ack(4).value());
    }
    fail_send = true;
    EXPECT_FALSE(call(p::encode(p::VideoFocusRequest{p::VideoFocusMode::native}).value()));
    EXPECT_TRUE(v.input_focus_allowed());
    v.reset();
    EXPECT_FALSE(v.input_focus_allowed());
}

TEST_F(AvSinkWire, DeferredCopiesStrippedBodyAndUnchangedHeaderWithoutPrematureAck) {
    EXPECT_FALSE(submit_deferred(data()));
    start_deferred();
    auto source = data();
    ASSERT_TRUE(submit_deferred(source));
    ASSERT_EQ(delivery.ids.size(), 1u);
    EXPECT_EQ(sent.size(), 1u);
    EXPECT_EQ(delivery.bodies.front(), Bytes(4, std::byte{0x55}));
    EXPECT_EQ(delivery.headers.front().channel, p::ChannelRole::media_audio);
    EXPECT_EQ(delivery.headers.front().sequence, 42u);
    EXPECT_EQ(delivery.headers.front().timestamp, aa::core::Nanoseconds{123});
    EXPECT_EQ(deferred.peer_timestamp(), 0x5555555555555555ULL);
    source.assign(source.size(), std::byte{0});
    EXPECT_EQ(delivery.bodies.front(), Bytes(4, std::byte{0x55}));
    const auto id = delivery.ids.front();
    EXPECT_EQ(id.role, p::ChannelRole::media_audio);
    EXPECT_EQ(id.session_id, -7);
    ASSERT_EQ(delivery.invalidations.size(), 1u);
    EXPECT_EQ(id.generation, delivery.invalidations.back().second);
    ASSERT_TRUE(deferred.complete_av_delivery(id, {}));
    ASSERT_EQ(sent.size(), 2u);
    EXPECT_EQ(sent.back(), p::encode_av_sink_ack(-7).value());
    ASSERT_TRUE(deferred.complete_av_delivery(id, {}));
    EXPECT_EQ(sent.size(), 2u);
}

TEST_F(AvSinkWire, DeferredSubmissionAndWorkerFailuresPreserveOriginalErrorWithoutCredit) {
    start_deferred();
    const aa::Error failure{aa::ErrorCode::audio_sink_unavailable};
    delivery.submission = failure;
    auto result = submit_deferred(data());
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error(), failure);
    const auto rejected = delivery.ids.back();
    EXPECT_EQ(sent.size(), 1u);
    delivery.submission = {};
    ASSERT_TRUE(submit_deferred(data()));
    const auto accepted = delivery.ids.back();
    EXPECT_NE(accepted.sequence, rejected.sequence);
    ASSERT_TRUE(deferred.complete_av_delivery(rejected, {}));
    result = deferred.complete_av_delivery(accepted, failure);
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error(), failure);
    EXPECT_EQ(sent.size(), 1u);
    ASSERT_TRUE(deferred.complete_av_delivery(accepted, {}));
    EXPECT_EQ(sent.size(), 1u);
    ASSERT_TRUE(submit_deferred(data()));
    ASSERT_TRUE(deferred.complete_av_delivery(delivery.ids.back(), {}));
    EXPECT_EQ(sent.size(), 2u);
}

TEST_F(AvSinkWire, DeferredAckFailureConsumesPendingAndCannotBeRetried) {
    start_deferred();
    ASSERT_TRUE(submit_deferred(data()));
    const auto id = delivery.ids.back();
    fail_send = true;
    const auto result = deferred.complete_av_delivery(id, {});
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error(), aa::Error{aa::ErrorCode::transport_io});
    fail_send = false;
    ASSERT_TRUE(deferred.complete_av_delivery(id, {}));
    ASSERT_TRUE(submit_deferred(p::encode(p::AvSinkStart{-7, 0}).value()));
    EXPECT_EQ(sent.size(), 1u);
    ASSERT_TRUE(submit_deferred(data()));
    ASSERT_TRUE(deferred.complete_av_delivery(delivery.ids.back(), {}));
    EXPECT_EQ(sent.size(), 2u);
}

TEST_F(AvSinkWire, DeferredPendingRejectsDataAndCodecCreditWithoutChangingTimestamp) {
    start_deferred();
    ASSERT_TRUE(submit_deferred(data()));
    auto other_data = data();
    other_data[2] = std::byte{0x66};
    for (const auto& bytes : {other_data, config(0)}) {
        const auto result = submit_deferred(bytes);
        ASSERT_FALSE(result);
        EXPECT_EQ(result.error(), aa::Error{aa::ErrorCode::ipc_queue_full});
    }
    EXPECT_EQ(delivery.ids.size(), 1u);
    EXPECT_EQ(sent.size(), 1u);
    EXPECT_EQ(deferred.peer_timestamp(), 0x5555555555555555ULL);
    ASSERT_TRUE(deferred.complete_av_delivery(delivery.ids.back(), {}));
    ASSERT_TRUE(submit_deferred(config(0)));
    EXPECT_EQ(sent.size(), 3u);
    EXPECT_EQ(delivery.ids.size(), 1u);
}

TEST_F(AvSinkWire, DeferredCompletionRequiresEveryIdFieldAndKeepsPendingOnMismatch) {
    start_deferred();
    ASSERT_TRUE(submit_deferred(data()));
    const auto id = delivery.ids.back();
    for (int field = 0; field < 4; ++field) {
        auto wrong = id;
        if (field == 0) { wrong.role = p::ChannelRole::system_audio; }
        if (field == 1) { ++wrong.generation; }
        if (field == 2) { ++wrong.sequence; }
        if (field == 3) { ++wrong.session_id; }
        ASSERT_TRUE(deferred.complete_av_delivery(wrong, {}));
        ASSERT_TRUE(deferred.complete_av_delivery(wrong, aa::Error{aa::ErrorCode::audio_decode_failed}));
        EXPECT_EQ(sent.size(), 1u);
        const auto blocked = submit_deferred(data());
        ASSERT_FALSE(blocked);
        EXPECT_EQ(blocked.error().code(), aa::ErrorCode::ipc_queue_full);
    }
    ASSERT_TRUE(deferred.complete_av_delivery(id, {}));
    EXPECT_EQ(sent.size(), 2u);
}

TEST_F(AvSinkWire, DeferredSameStartPreservesPendingButStreamChangesInvalidateIt) {
    start_deferred();
    ASSERT_TRUE(submit_deferred(data()));
    const auto first = delivery.ids.back();
    const auto invalidations = delivery.invalidations.size();
    ASSERT_TRUE(submit_deferred(p::encode(p::AvSinkStart{-7, 0}).value()));
    EXPECT_EQ(delivery.invalidations.size(), invalidations);
    ASSERT_TRUE(deferred.complete_av_delivery(first, {}));
    EXPECT_EQ(sent.size(), 2u);
    for (int operation = 0; operation < 4; ++operation) {
        SCOPED_TRACE(operation);
        ASSERT_TRUE(submit_deferred(data()));
        const auto old = delivery.ids.back();
        if (operation == 0) {
            ASSERT_TRUE(submit_deferred(p::encode(p::AvSinkStop{}).value()));
            EXPECT_FALSE(submit_deferred(data()));
            ASSERT_TRUE(submit_deferred(p::encode(p::AvSinkStart{-7, 0}).value()));
        } else if (operation == 1) {
            ASSERT_TRUE(submit_deferred(p::encode(p::AvSinkStart{19, 0}).value()));
        } else {
            if (operation == 3) { deferred.reset(); }
            ASSERT_TRUE(submit_deferred(p::encode(p::AvSinkSetup{p::AvSinkCodec::pcm}).value()));
            EXPECT_FALSE(submit_deferred(data()));
            ASSERT_TRUE(submit_deferred(p::encode(p::AvSinkStart{-7, 0}).value()));
        }
        ASSERT_TRUE(submit_deferred(data()));
        const auto current = delivery.ids.back();
        EXPECT_GT(current.generation, old.generation);
        EXPECT_EQ(delivery.invalidations.back(), (std::pair{current.role, current.generation}));
        const auto before = sent.size();
        ASSERT_TRUE(deferred.complete_av_delivery(old, {}));
        ASSERT_TRUE(deferred.complete_av_delivery(old, aa::Error{aa::ErrorCode::audio_sink_unavailable}));
        EXPECT_EQ(sent.size(), before);
        ASSERT_TRUE(deferred.complete_av_delivery(current, {}));
        EXPECT_EQ(sent.size(), before + 1);
        EXPECT_EQ(sent.back(), p::encode_av_sink_ack(current.session_id).value());
    }
}

TEST_F(AvSinkWire, DeferredVideoRetainsStagedCreditsCombinedHeadersAndSynchronousNativeDiscard) {
    aa::channels::AvSink v{video(), delivery.callbacks(), send};
    const auto call = [&](const Bytes& bytes) { return v.on_message({{p::ChannelRole::video, 8, aa::core::Nanoseconds{321}}, bytes}); };
    ASSERT_TRUE(call(p::encode(p::AvSinkSetup{p::AvSinkCodec::h264}).value()));
    ASSERT_TRUE(call(config()));
    EXPECT_EQ(sent.size(), 2u);
    ASSERT_TRUE(call(p::encode(p::AvSinkStart{6, 0}).value()));
    EXPECT_EQ(sent.size(), 3u);
    ASSERT_TRUE(call(data()));
    ASSERT_EQ(delivery.bodies.size(), 1u);
    EXPECT_EQ(delivery.bodies.back().size(), 7u);
    EXPECT_EQ(delivery.headers.back().sequence, 8u);
    EXPECT_EQ(delivery.headers.back().timestamp, aa::core::Nanoseconds{321});
    EXPECT_EQ(sent.size(), 3u);
    const auto blocked = call(config());
    ASSERT_FALSE(blocked);
    EXPECT_EQ(blocked.error().code(), aa::ErrorCode::ipc_queue_full);
    ASSERT_TRUE(v.complete_av_delivery(delivery.ids.back(), {}));
    ASSERT_TRUE(call(config()));
    ASSERT_TRUE(call(p::encode(p::VideoFocusRequest{p::VideoFocusMode::native}).value()));
    const auto before = sent.size();
    ASSERT_TRUE(call(data()));
    EXPECT_EQ(delivery.ids.size(), 1u);
    EXPECT_EQ(sent.size(), before + 1);
    ASSERT_TRUE(call(p::encode(p::VideoFocusRequest{p::VideoFocusMode::projected}).value()));
    ASSERT_TRUE(call(data()));
    EXPECT_EQ(delivery.bodies.back().size(), 4u);
    ASSERT_TRUE(v.complete_av_delivery(delivery.ids.back(), {}));
}

TEST_F(AvSinkWire, DeferredReplacementUsesSessionOwnedGenerationInsteadOfReusingIds) {
    std::uint64_t generation = 0;
    aa::channels::AvDeliveryId retired{};
    {
        aa::channels::AvSink original{audio(), delivery.callbacks(), send, generation};
        const auto call = [&](const Bytes& bytes) { return original.on_message({{p::ChannelRole::media_audio, 42, {}}, bytes}); };
        ASSERT_TRUE(call(p::encode(p::AvSinkSetup{}).value()));
        ASSERT_TRUE(call(p::encode(p::AvSinkStart{-7, 0}).value()));
        ASSERT_TRUE(call(data()));
        retired = delivery.ids.back();
        original.reset();
    }
    aa::channels::AvSink replacement{audio(), delivery.callbacks(), send, generation};
    const auto call = [&](const Bytes& bytes) { return replacement.on_message({{p::ChannelRole::media_audio, 42, {}}, bytes}); };
    ASSERT_TRUE(call(p::encode(p::AvSinkSetup{}).value()));
    ASSERT_TRUE(call(p::encode(p::AvSinkStart{-7, 0}).value()));
    ASSERT_TRUE(call(data()));
    const auto current = delivery.ids.back();
    EXPECT_EQ(current.sequence, retired.sequence);
    EXPECT_GT(current.generation, retired.generation);
    const auto before = sent.size();
    ASSERT_TRUE(replacement.complete_av_delivery(retired, {}));
    EXPECT_EQ(sent.size(), before);
    ASSERT_TRUE(replacement.complete_av_delivery(current, {}));
    EXPECT_EQ(sent.size(), before + 1);
}
} // namespace

TEST_F(AvSinkWire, AnnouncedFallbackIndexCarriesSelectedProfileAndCannotChangeInSession) {
    auto descriptor = video();
    std::get<p::VideoConfiguration>(descriptor.configuration).profiles = {{1920,1080,60},{800,480,30}};
    aa::channels::AvSink v{descriptor, raw, send};
    auto call = [&](const Bytes& b) { return v.on_message({{p::ChannelRole::video,0,{}},b}); };
    ASSERT_TRUE(call(p::encode(p::AvSinkSetup{p::AvSinkCodec::h264}).value()));
    EXPECT_FALSE(call(p::encode(p::AvSinkStart{1,2}).value()));
    ASSERT_TRUE(call(p::encode(p::AvSinkStart{1,1}).value()));
    ASSERT_TRUE(call(data()));
    EXPECT_EQ(raw.header.video_profile, (p::VideoProfile{800,480,30}));
    EXPECT_FALSE(call(p::encode(p::AvSinkStart{1,0}).value()));
    ASSERT_TRUE(call(p::encode(p::AvSinkStart{2,0}).value()));
    ASSERT_TRUE(call(data()));
    EXPECT_EQ(raw.header.video_profile, (p::VideoProfile{1920,1080,60}));
    v.reset();
    EXPECT_FALSE(call(p::encode(p::AvSinkStart{3,0}).value()));
}

TEST_F(AvSinkWire, SetupCodecRestrictsReadyMembershipToConfiguredProfiles) {
    auto descriptor = video();
    std::get<p::VideoConfiguration>(descriptor.configuration).profiles = {
        {1920,1080,60}, {1920,1080,30,p::VideoCodec::h265}};
    aa::channels::AvSink v{descriptor,raw,send};
    auto call = [&](const Bytes& b) { return v.on_message({{p::ChannelRole::video,0,{}},b}); };
    ASSERT_TRUE(call(p::encode(p::AvSinkSetup{p::AvSinkCodec::h264}).value()));
    EXPECT_FALSE(call(p::encode(p::AvSinkStart{1,1}).value()));
    ASSERT_TRUE(call(p::encode(p::AvSinkSetup{p::AvSinkCodec::h265}).value()));
    EXPECT_FALSE(call(p::encode(p::AvSinkStart{2,0}).value()));
    ASSERT_TRUE(call(p::encode(p::AvSinkStart{2,1}).value()));
    ASSERT_TRUE(call(data()));
    ASSERT_TRUE(raw.header.video_profile);
    EXPECT_EQ(raw.header.video_profile->codec,p::VideoCodec::h265);
}

TEST_F(AvSinkWire, SetupAndStartAcceptMoreThanEightAnnouncedProfilesAndIndexAtOrAboveEight) {
    auto descriptor = video();
    auto& profiles = std::get<p::VideoConfiguration>(descriptor.configuration).profiles;
    profiles.clear();
    for (const auto r : p::kVideoResolutions) {
        for (const auto fps : {std::uint8_t{30}, std::uint8_t{60}}) {
            profiles.push_back({r.width, r.height, fps, p::VideoCodec::h264});
        }
    }
    ASSERT_GT(profiles.size(), 10u);
    aa::channels::AvSink v{descriptor, raw, send};
    auto call = [&](const Bytes& b) { return v.on_message({{p::ChannelRole::video, 0, {}}, b}); };
    ASSERT_TRUE(call(p::encode(p::AvSinkSetup{p::AvSinkCodec::h264}).value()));
    ASSERT_TRUE(call(p::encode(p::AvSinkStart{1, 9}).value()));
    ASSERT_TRUE(call(data()));
    EXPECT_EQ(raw.header.video_profile, profiles[9]);
}

TEST_F(AvSinkWire, RequestVideoIdrResendsProjectedVideoFocusNotificationOnlyWhenProjecting) {
    auto descriptor = video();
    std::get<p::VideoConfiguration>(descriptor.configuration).profiles = {
        {1920, 1080, 60, p::VideoCodec::h264}, {1280, 720, 30, p::VideoCodec::h264}};
    aa::channels::AvSink v{descriptor, raw, send};
    auto call = [&](const Bytes& b) { return v.on_message({{p::ChannelRole::video, 0, {}}, b}); };

    EXPECT_FALSE(v.video_projecting());
    EXPECT_FALSE(v.selected_profile().has_value());
    const auto before_ready = v.request_video_idr();
    ASSERT_FALSE(before_ready);
    EXPECT_EQ(before_ready.error().code(), aa::ErrorCode::session_illegal_transition);
    EXPECT_TRUE(sent.empty());

    ASSERT_TRUE(call(p::encode(p::AvSinkSetup{p::AvSinkCodec::h264}).value()));
    EXPECT_FALSE(v.video_projecting());
    const auto before_start = v.request_video_idr();
    ASSERT_FALSE(before_start);
    EXPECT_EQ(before_start.error().code(), aa::ErrorCode::session_illegal_transition);

    ASSERT_TRUE(call(p::encode(p::AvSinkStart{1, 1}).value()));
    EXPECT_TRUE(v.video_projecting());
    ASSERT_TRUE(v.selected_profile().has_value());
    EXPECT_EQ(*v.selected_profile(), (p::VideoProfile{1280, 720, 30, p::VideoCodec::h264}));
    const auto initial_count = sent.size();
    ASSERT_GE(initial_count, 2u);

    ASSERT_TRUE(v.request_video_idr());
    ASSERT_EQ(sent.size(), initial_count + 1u);
    const auto expected_focus =
        p::encode(p::VideoFocusNotification{p::VideoFocusMode::projected, true}).value();
    EXPECT_EQ(sent.back(), expected_focus);

    ASSERT_TRUE(call(p::encode(p::VideoFocusRequest{p::VideoFocusMode::native}).value()));
    EXPECT_FALSE(v.video_projecting());
    const auto count_after_native = sent.size();
    const auto while_native = v.request_video_idr();
    ASSERT_FALSE(while_native);
    EXPECT_EQ(while_native.error().code(), aa::ErrorCode::session_illegal_transition);
    EXPECT_EQ(sent.size(), count_after_native);

    ASSERT_TRUE(call(p::encode(p::VideoFocusRequest{p::VideoFocusMode::projected}).value()));
    EXPECT_TRUE(v.video_projecting());
    ASSERT_TRUE(v.request_video_idr());
    EXPECT_EQ(sent.size(), count_after_native + 2u);
}

TEST_F(AvSinkWire, VideoStartCallbackIsBestEffortExceptFocusRestoreFailure) {
    // #183 review: the startup IDR request made at video start must not tear
    // the session down on a transient failure; only a failed focus restore is
    // fatal, as on every other IDR path.
    for (const auto code : {aa::ErrorCode::transport_closed, aa::ErrorCode::session_illegal_transition,
                            aa::ErrorCode::channel_focus_restore_failed}) {
        aa::channels::AvSink v{video(), raw, send};
        int calls = 0;
        v.set_on_video_start([&]() -> aa::core::Result<void> { ++calls; return aa::Error{code}; });
        auto call = [&](const Bytes& b) { return v.on_message({{p::ChannelRole::video, 0, {}}, b}); };
        ASSERT_TRUE(call(p::encode(p::AvSinkSetup{p::AvSinkCodec::h264}).value()));
        const auto started = call(p::encode(p::AvSinkStart{1, 0}).value());
        EXPECT_EQ(calls, 1);
        if (code == aa::ErrorCode::channel_focus_restore_failed) {
            ASSERT_FALSE(started);
            EXPECT_EQ(started.error().code(), code);
        } else {
            EXPECT_TRUE(started) << static_cast<int>(code);
            EXPECT_TRUE(v.video_projecting());
        }
    }
}

TEST_F(AvSinkWire, RequestVideoIdrTransitionTogglesNativeThenRestoresExactPriorFocus) {
    aa::channels::AvSink v{video(), raw, send};
    auto call = [&](const Bytes& b) { return v.on_message({{p::ChannelRole::video, 0, {}}, b}); };

    ASSERT_TRUE(call(p::encode(p::AvSinkSetup{p::AvSinkCodec::h264}).value()));
    ASSERT_TRUE(call(p::encode(p::AvSinkStart{1, 0}).value()));
    ASSERT_TRUE(v.video_projecting());
    ASSERT_TRUE(v.input_focus_allowed());

    // Nudge sends only the unchanged focus mode.
    const auto before_nudge = sent.size();
    ASSERT_TRUE(v.request_video_idr(false));
    ASSERT_EQ(sent.size(), before_nudge + 1u);
    EXPECT_EQ(sent.back(), p::encode(p::VideoFocusNotification{p::VideoFocusMode::projected, true}).value());

    // Transition sends native followed by projected in order.
    const auto before_transition = sent.size();
    ASSERT_TRUE(v.request_video_idr(true));
    ASSERT_EQ(sent.size(), before_transition + 2u);
    EXPECT_EQ(sent[before_transition],
              p::encode(p::VideoFocusNotification{p::VideoFocusMode::native, true}).value());
    EXPECT_EQ(sent[before_transition + 1],
              p::encode(p::VideoFocusNotification{p::VideoFocusMode::projected, true}).value());
    EXPECT_TRUE(v.video_projecting());
    EXPECT_TRUE(v.input_focus_allowed());

    // Preserve projected_no_input_focus across transition too.
    ASSERT_TRUE(call(p::encode(p::VideoFocusRequest{p::VideoFocusMode::projected_no_input_focus}).value()));
    ASSERT_TRUE(v.video_projecting());
    EXPECT_FALSE(v.input_focus_allowed());
    const auto before_no_input = sent.size();
    ASSERT_TRUE(v.request_video_idr(true));
    ASSERT_EQ(sent.size(), before_no_input + 2u);
    EXPECT_EQ(sent[before_no_input],
              p::encode(p::VideoFocusNotification{p::VideoFocusMode::native, true}).value());
    EXPECT_EQ(sent[before_no_input + 1],
              p::encode(p::VideoFocusNotification{p::VideoFocusMode::projected_no_input_focus, true}).value());
    EXPECT_TRUE(v.video_projecting());
    EXPECT_FALSE(v.input_focus_allowed());

    // Send failure on first transition frame aborts without sending second.
    bool fail_next = false;
    aa::channels::AvSink failing_v{video(), raw, [&](Bytes payload) -> aa::core::Result<void> {
        if (fail_next) {
            fail_next = false;
            return aa::Error{aa::ErrorCode::transport_io};
        }
        sent.push_back(std::move(payload));
        return {};
    }};
    auto call_failing = [&](const Bytes& b) {
        return failing_v.on_message({{p::ChannelRole::video, 0, {}}, b});
    };
    ASSERT_TRUE(call_failing(p::encode(p::AvSinkSetup{p::AvSinkCodec::h264}).value()));
    ASSERT_TRUE(call_failing(p::encode(p::AvSinkStart{1, 0}).value()));
    const auto before_fail = sent.size();
    fail_next = true;
    const auto failed = failing_v.request_video_idr(true);
    EXPECT_FALSE(failed);
    EXPECT_EQ(failed.error().code(), aa::ErrorCode::transport_io);
    EXPECT_EQ(sent.size(), before_fail);
    EXPECT_TRUE(failing_v.video_projecting());
    EXPECT_TRUE(failing_v.input_focus_allowed());
}

TEST_F(AvSinkWire, RequestVideoIdrPartialRestoreFailureLeavesNativeWithoutReplay) {
    for (const auto initial_mode :
         {p::VideoFocusMode::projected, p::VideoFocusMode::projected_no_input_focus}) {
        SCOPED_TRACE(initial_mode == p::VideoFocusMode::projected ? "projected" : "projected_no_input_focus");
        std::vector<Bytes> local_sent;
        auto fail_code = aa::ErrorCode::transport_io;
        std::optional<std::size_t> fail_at_attempt;
        std::size_t attempts = 0;
        Raw local_raw;
        aa::channels::AvSink v{video(), local_raw, [&](Bytes payload) -> aa::core::Result<void> {
            const auto attempt = ++attempts;
            if (fail_at_attempt && attempt == *fail_at_attempt) {
                return aa::Error{fail_code};
            }
            local_sent.push_back(std::move(payload));
            return {};
        }};
        auto call = [&](const Bytes& b) {
            return v.on_message({{p::ChannelRole::video, 0, {}}, b});
        };
        ASSERT_TRUE(call(p::encode(p::AvSinkSetup{p::AvSinkCodec::h264}).value()));
        ASSERT_TRUE(call(p::encode(p::AvSinkStart{1, 0}).value()));
        if (initial_mode == p::VideoFocusMode::projected_no_input_focus) {
            ASSERT_TRUE(call(p::encode(p::VideoFocusRequest{initial_mode}).value()));
        }
        ASSERT_TRUE(v.video_projecting());
        EXPECT_EQ(v.input_focus_allowed(), initial_mode == p::VideoFocusMode::projected);

        // First-send failure (sending native) preserves focus mode and returns original error.
        fail_at_attempt = attempts + 1;
        const auto first_fail = v.request_video_idr(true);
        ASSERT_FALSE(first_fail);
        EXPECT_EQ(first_fail.error().code(), aa::ErrorCode::transport_io);
        EXPECT_TRUE(v.video_projecting());
        EXPECT_EQ(v.input_focus_allowed(), initial_mode == p::VideoFocusMode::projected);

        // A phone found dead during the restore ends the link, not the receiver (#504).
        fail_code = aa::ErrorCode::transport_peer_silent;
        fail_at_attempt = attempts + 2;
        const auto silent = v.request_video_idr(true);
        ASSERT_FALSE(silent);
        EXPECT_EQ(silent.error().code(), aa::ErrorCode::transport_peer_silent);
        fail_code = aa::ErrorCode::transport_io;

        // Second-send failure (after native succeeded) transitions to native and returns typed error.
        const auto sent_before = local_sent.size();
        fail_at_attempt = attempts + 2; // 1st succeeds (native), 2nd fails (restore).
        const auto partial_fail = v.request_video_idr(true);
        ASSERT_FALSE(partial_fail);
        EXPECT_EQ(partial_fail.error().code(), aa::ErrorCode::channel_focus_restore_failed);
        ASSERT_EQ(local_sent.size(), sent_before + 1u);
        EXPECT_EQ(local_sent.back(),
                  p::encode(p::VideoFocusNotification{p::VideoFocusMode::native, true}).value());
        EXPECT_FALSE(v.video_projecting());
        EXPECT_FALSE(v.input_focus_allowed());

        // Subsequent IDR calls fail cleanly without replaying native; media frames discard in native.
        fail_at_attempt.reset();
        const auto sends_after_partial = local_sent.size();
        const auto retry_transition = v.request_video_idr(true);
        ASSERT_FALSE(retry_transition);
        EXPECT_EQ(retry_transition.error().code(), aa::ErrorCode::session_illegal_transition);
        const auto retry_nudge = v.request_video_idr(false);
        ASSERT_FALSE(retry_nudge);
        EXPECT_EQ(retry_nudge.error().code(), aa::ErrorCode::session_illegal_transition);
        EXPECT_EQ(local_sent.size(), sends_after_partial);

        ASSERT_TRUE(call(data()));
        EXPECT_TRUE(local_raw.received.empty());
        EXPECT_EQ(local_sent.size(), sends_after_partial + 1u);
    }
}


namespace {

// Credit window + playout (2026-11-20): a deferred audio sink advertises its
// credit window as max_unacked and holds up to that many deliveries at once.
struct WindowedSink final {
    std::vector<Bytes> sent;
    DeliveryRecorder delivery;
    aa::channels::AvSink sink;

    explicit WindowedSink(std::uint32_t window)
        : sink{audio(), [&] {
                   auto callbacks = delivery.callbacks();
                   callbacks.window = window;
                   return callbacks;
               }(),
               [this](Bytes bytes) -> aa::core::Result<void> {
                   sent.push_back(std::move(bytes));
                   return {};
               }} {
        delivery.submission = {};
    }

    aa::core::Result<void> on(const Bytes& bytes) {
        return sink.on_message({{p::ChannelRole::media_audio, 42, aa::core::Nanoseconds{123}}, bytes});
    }
};

} // namespace

TEST(AvSinkCreditWindow, ReadyAdvertisesTheWindowAndHoldsThatManyDeliveries) {
    WindowedSink windowed{4};
    ASSERT_TRUE(windowed.on(p::encode(p::AvSinkSetup{p::AvSinkCodec::pcm}).value()));
    ASSERT_EQ(windowed.sent.size(), 1u);
    const std::array<std::uint32_t, 1> indices{0};
    EXPECT_EQ(windowed.sent.front(), p::encode_av_sink_ready(indices, 4).value());
    EXPECT_NE(windowed.sent.front(), p::encode_av_sink_ready().value());
    ASSERT_TRUE(windowed.on(p::encode(p::AvSinkStart{-7, 0}).value()));
    for (int i = 0; i < 4; ++i) { ASSERT_TRUE(windowed.on(data())); }
    ASSERT_EQ(windowed.delivery.ids.size(), 4u);
    // The phone may not send past its window: a fifth unacknowledged chunk is refused.
    const auto over = windowed.on(data());
    ASSERT_FALSE(over);
    EXPECT_EQ(over.error().code(), aa::ErrorCode::ipc_queue_full);
    ASSERT_TRUE(windowed.sink.last_queue_rejection());
    EXPECT_EQ(windowed.sink.last_queue_rejection()->items, 4u);
    EXPECT_EQ(windowed.sink.last_queue_rejection()->capacity, 4u);
    EXPECT_EQ(windowed.sent.size(), 1u);
    // Each completion sends exactly one ack and frees one slot of the window.
    const auto& ids = windowed.delivery.ids;
    ASSERT_TRUE(windowed.sink.complete_av_delivery(ids[0], {}));
    EXPECT_EQ(windowed.sent.size(), 2u);
    EXPECT_EQ(windowed.sent.back(), p::encode_av_sink_ack(-7).value());
    ASSERT_TRUE(windowed.on(data()));
    ASSERT_EQ(windowed.delivery.ids.size(), 5u);
    // A duplicate or stale completion is ignored without an ack.
    ASSERT_TRUE(windowed.sink.complete_av_delivery(ids[0], {}));
    EXPECT_EQ(windowed.sent.size(), 2u);
    // Completions are matched by ID, not position.
    ASSERT_TRUE(windowed.sink.complete_av_delivery(ids[2], {}));
    ASSERT_TRUE(windowed.sink.complete_av_delivery(ids[1], {}));
    ASSERT_TRUE(windowed.sink.complete_av_delivery(ids[3], {}));
    ASSERT_TRUE(windowed.sink.complete_av_delivery(ids[4], {}));
    EXPECT_EQ(windowed.sent.size(), 6u);
    for (std::size_t i = 1; i < windowed.sent.size(); ++i) {
        EXPECT_EQ(windowed.sent[i], p::encode_av_sink_ack(-7).value());
    }
    for (int i = 0; i < 4; ++i) { ASSERT_TRUE(windowed.on(data())); }
}

TEST(AvSinkCreditWindow, StopInvalidatesEveryPendingDeliveryAndAFailureSendsNoAck) {
    WindowedSink windowed{3};
    ASSERT_TRUE(windowed.on(p::encode(p::AvSinkSetup{p::AvSinkCodec::pcm}).value()));
    ASSERT_TRUE(windowed.on(p::encode(p::AvSinkStart{-7, 0}).value()));
    for (int i = 0; i < 3; ++i) { ASSERT_TRUE(windowed.on(data())); }
    const auto ids = windowed.delivery.ids;
    // A failed delivery surfaces its error and still frees its slot, without an ack.
    EXPECT_FALSE(windowed.sink.complete_av_delivery(ids[0], aa::Error{aa::ErrorCode::audio_sink_unavailable}));
    EXPECT_EQ(windowed.sent.size(), 1u);
    ASSERT_TRUE(windowed.on(data()));
    ASSERT_TRUE(windowed.on(p::encode(p::AvSinkStop{}).value()));
    ASSERT_FALSE(windowed.delivery.invalidations.empty());
    // After the stop every old delivery is stale.
    for (const auto& id : windowed.delivery.ids) {
        ASSERT_TRUE(windowed.sink.complete_av_delivery(id, {}));
    }
    EXPECT_EQ(windowed.sent.size(), 1u);
    ASSERT_TRUE(windowed.on(p::encode(p::AvSinkStart{-8, 0}).value()));
    for (int i = 0; i < 3; ++i) { ASSERT_TRUE(windowed.on(data())); }
    EXPECT_FALSE(windowed.on(data()));
}

TEST(AvSinkCreditWindow, StopAndWaitIsTheDefaultWindow) {
    WindowedSink windowed{1};
    ASSERT_TRUE(windowed.on(p::encode(p::AvSinkSetup{p::AvSinkCodec::pcm}).value()));
    EXPECT_EQ(windowed.sent.front(), p::encode_av_sink_ready().value());
    ASSERT_TRUE(windowed.on(p::encode(p::AvSinkStart{-7, 0}).value()));
    ASSERT_TRUE(windowed.on(data()));
    const auto over = windowed.on(data());
    ASSERT_FALSE(over);
    EXPECT_EQ(over.error().code(), aa::ErrorCode::ipc_queue_full);
    EXPECT_EQ(aa::channels::DeferredAvDelivery{}.window, 1u);
}

TEST(AvSinkCreditWindow, VideoAdvertisesConfiguredWindowAndClampsZeroToOne) {
    const std::array<std::uint32_t, 2> indices{0, 1};
    {
        Raw raw;
        std::vector<Bytes> sent;
        aa::channels::AvSink sink{video(), raw, [&](Bytes bytes) -> aa::core::Result<void> {
            sent.push_back(std::move(bytes));
            return {};
        }, 4};
        ASSERT_TRUE(sink.on_message({{p::ChannelRole::video, 1, aa::core::Nanoseconds{10}},
                                     p::encode(p::AvSinkSetup{p::AvSinkCodec::h264}).value()}));
        ASSERT_EQ(sent.size(), 2u);
        EXPECT_EQ(sent[0], p::encode_av_sink_ready(indices, 4).value());
        EXPECT_NE(sent[0], p::encode_av_sink_ready(indices, 1).value());
        ASSERT_TRUE(sink.on_message({{p::ChannelRole::video, 2, aa::core::Nanoseconds{20}},
                                     p::encode(p::AvSinkStart{-7, 0}).value()}));
        for (int i = 0; i < 4; ++i) {
            ASSERT_TRUE(sink.on_message({{p::ChannelRole::video, static_cast<std::uint64_t>(3 + i),
                                          aa::core::Nanoseconds{30 + i}}, data()}));
        }
        EXPECT_EQ(raw.received.size(), 4u);
        EXPECT_EQ(sent.size(), 6u);
        EXPECT_EQ(sent.back(), p::encode_av_sink_ack(-7).value());
    }
    for (const std::uint32_t configured : {0u, 1u}) {
        Raw raw;
        std::vector<Bytes> sent;
        aa::channels::AvSink sink{video(), raw, [&](Bytes bytes) -> aa::core::Result<void> {
            sent.push_back(std::move(bytes));
            return {};
        }, configured};
        ASSERT_TRUE(sink.on_message({{p::ChannelRole::video, 1, aa::core::Nanoseconds{10}},
                                     p::encode(p::AvSinkSetup{p::AvSinkCodec::h264}).value()}));
        ASSERT_EQ(sent.size(), 2u);
        EXPECT_EQ(sent[0], p::encode_av_sink_ready(indices, 1).value());
    }
}

TEST(AvSinkCreditWindow, VideoDeferredReadyObservationMatchesAdvertisedWindow) {
    DeliveryRecorder delivery;
    std::vector<Bytes> sent;
    std::vector<aa::channels::AvObservation> observed;
    auto callbacks = delivery.callbacks();
    callbacks.window = 4;
    callbacks.observe = [&](const aa::channels::AvObservation& value) {
        observed.push_back(value);
    };
    aa::channels::AvSink sink{video(), std::move(callbacks),
                              [&](Bytes bytes) -> aa::core::Result<void> {
                                  sent.push_back(std::move(bytes));
                                  return {};
                              }};
    ASSERT_TRUE(sink.on_message({{p::ChannelRole::video, 1, aa::core::Nanoseconds{10}},
                                 p::encode(p::AvSinkSetup{p::AvSinkCodec::h264}).value()}));
    const std::array<std::uint32_t, 2> indices{0, 1};
    ASSERT_EQ(sent.size(), 2u);
    EXPECT_EQ(sent[0], p::encode_av_sink_ready(indices, 4).value());
    const auto ready = std::find_if(observed.begin(), observed.end(), [](const auto& ev) {
        return ev.event == aa::channels::AvCreditEvent::ready;
    });
    ASSERT_NE(ready, observed.end());
    EXPECT_EQ(ready->count, 4u);
}

// #330: legal four-picture bursts on the video credit window (max_unacked 4)
// across a held IDR and across a stream restart. One ordered log holds every
// picture the sink hands downstream and every payload it sends the phone, so a
// lost, duplicated, reordered or wrong-session ACK changes the log.
namespace {
struct VideoBurstLog final : p::MessageSink {
    std::vector<std::string> events;
    aa::core::Result<void> on_message(const p::MessageView& message) override {
        events.push_back(picture_event(message));
        return {};
    }
    static std::string picture_event(const p::MessageView& message) {
        const auto session = message.header.video_session ? std::to_string(*message.header.video_session) : "-";
        return "picture s" + session + " tag" + std::to_string(std::to_integer<int>(message.payload.back()))
            + " bytes" + std::to_string(message.payload.size());
    }
    aa::channels::AvSink::Send send() {
        return [this](Bytes bytes) -> aa::core::Result<void> {
            events.push_back(describe(bytes));
            return {};
        };
    }
    static std::string describe(const Bytes& bytes) {
        for (const std::int32_t session : {3, 4}) {
            if (bytes == p::encode_av_sink_ack(session).value()) { return "ack s" + std::to_string(session); }
        }
        const std::array<std::uint32_t, 2> indices{0, 1};
        if (bytes == p::encode_av_sink_ready(indices, 4).value()) { return "ready 4"; }
        return "other";
    }
};
// One coded picture: the data header (timestamp) then a body ending in `tag`.
Bytes picture(std::uint8_t tag, std::size_t size = 4) {
    auto bytes = data(size);
    std::fill(bytes.begin() + 10, bytes.end(), std::byte{tag});
    return bytes;
}
aa::core::Result<void> on_video(aa::channels::AvSink& sink, const Bytes& bytes) {
    static std::uint64_t sequence = 0;
    return sink.on_message({{p::ChannelRole::video, ++sequence, aa::core::Nanoseconds{10}}, bytes});
}
const Bytes& kIdr() { static const auto bytes = picture(0x65); return bytes; }
} // namespace

TEST(AvSinkCreditWindow, VideoFourPictureBurstAcrossAHeldIdrAcksEveryPictureInOrder) {
    VideoBurstLog log;
    aa::channels::AvSink sink{video(), log, log.send(), 4};
    ASSERT_TRUE(on_video(sink, p::encode(p::AvSinkSetup{p::AvSinkCodec::h264}).value()));
    // The parameter sets arrive before the start: their credit is staged and
    // the bytes are held until they lead the IDR.
    ASSERT_TRUE(on_video(sink, config()));
    ASSERT_TRUE(on_video(sink, p::encode(p::AvSinkStart{3, 0}).value()));
    // The phone uses its whole window back to back: IDR, then three P pictures.
    ASSERT_TRUE(on_video(sink, kIdr()));
    for (std::uint8_t tag = 1; tag <= 3; ++tag) { ASSERT_TRUE(on_video(sink, picture(tag))); }
    const std::vector<std::string> expected{
        "ready 4", "other" /* focus */, "ack s3" /* staged codec config */,
        "picture s3 tag101 bytes7" /* 3 held config bytes + IDR */, "ack s3",
        "picture s3 tag1 bytes4", "ack s3",
        "picture s3 tag2 bytes4", "ack s3",
        "picture s3 tag3 bytes4", "ack s3"};
    EXPECT_EQ(log.events, expected);
}

TEST(AvSinkCreditWindow, VideoDeferredBurstHoldsTheIdrAndAcksEachCompletionOnce) {
    DeliveryRecorder delivery;
    std::vector<Bytes> sent;
    auto callbacks = delivery.callbacks();
    callbacks.window = 4;
    aa::channels::AvSink sink{video(), std::move(callbacks), [&](Bytes bytes) -> aa::core::Result<void> {
        sent.push_back(std::move(bytes));
        return {};
    }};
    ASSERT_TRUE(on_video(sink, p::encode(p::AvSinkSetup{p::AvSinkCodec::h264}).value()));
    ASSERT_TRUE(on_video(sink, p::encode(p::AvSinkStart{3, 0}).value()));
    ASSERT_TRUE(on_video(sink, config()));
    ASSERT_EQ(sent.size(), 3u); // ready, focus, codec config ack
    // The IDR stays held downstream while three P pictures fill the window.
    ASSERT_TRUE(on_video(sink, kIdr()));
    for (std::uint8_t tag = 1; tag <= 3; ++tag) { ASSERT_TRUE(on_video(sink, picture(tag))); }
    ASSERT_EQ(delivery.ids.size(), 4u);
    EXPECT_EQ(sent.size(), 3u);
    EXPECT_EQ(delivery.bodies[0].size(), 7u); // held config + IDR
    // A fifth picture is past the advertised credit.
    const auto over = on_video(sink, picture(4));
    ASSERT_FALSE(over);
    EXPECT_EQ(over.error().code(), aa::ErrorCode::ipc_queue_full);
    // Completions in order give exactly one ACK each for the current session.
    for (std::size_t i = 0; i < 4; ++i) {
        ASSERT_TRUE(sink.complete_av_delivery(delivery.ids[i], {}));
        ASSERT_EQ(sent.size(), 4u + i) << i;
        EXPECT_EQ(sent.back(), p::encode_av_sink_ack(3).value()) << i;
        // A duplicate completion never earns a second ACK.
        ASSERT_TRUE(sink.complete_av_delivery(delivery.ids[i], {}));
        EXPECT_EQ(sent.size(), 4u + i) << i;
    }
}

TEST(AvSinkCreditWindow, VideoFourPictureBurstAcrossAStreamRestartAcksEachPictureForItsSession) {
    VideoBurstLog log;
    aa::channels::AvSink sink{video(), log, log.send(), 4};
    ASSERT_TRUE(on_video(sink, p::encode(p::AvSinkSetup{p::AvSinkCodec::h264}).value()));
    ASSERT_TRUE(on_video(sink, p::encode(p::AvSinkStart{3, 0}).value()));
    ASSERT_TRUE(on_video(sink, kIdr()));
    ASSERT_TRUE(on_video(sink, picture(1)));
    // The phone restarts its encoder mid-burst: a new session, new parameter
    // sets and a new IDR, then one more P picture.
    ASSERT_TRUE(on_video(sink, p::encode(p::AvSinkStart{4, 1}).value()));
    ASSERT_TRUE(on_video(sink, config()));
    ASSERT_TRUE(on_video(sink, kIdr()));
    ASSERT_TRUE(on_video(sink, picture(2)));
    const std::vector<std::string> expected{
        "ready 4", "other" /* focus */,
        "picture s3 tag101 bytes4", "ack s3",
        "picture s3 tag1 bytes4", "ack s3",
        "ack s4" /* codec config */,
        "picture s4 tag101 bytes7", "ack s4",
        "picture s4 tag2 bytes4", "ack s4"};
    EXPECT_EQ(log.events, expected);
}

TEST(AvSinkCreditWindow, VideoDeferredBurstAcrossAStreamRestartNeverAcksTheRetiredSession) {
    DeliveryRecorder delivery;
    std::vector<Bytes> sent;
    auto callbacks = delivery.callbacks();
    callbacks.window = 4;
    std::uint64_t generations = 0;
    aa::channels::AvSink sink{video(), std::move(callbacks), [&](Bytes bytes) -> aa::core::Result<void> {
        sent.push_back(std::move(bytes));
        return {};
    }, generations};
    ASSERT_TRUE(on_video(sink, p::encode(p::AvSinkSetup{p::AvSinkCodec::h264}).value()));
    ASSERT_TRUE(on_video(sink, p::encode(p::AvSinkStart{3, 0}).value()));
    // Session 3: a held IDR and one P picture, neither completed.
    ASSERT_TRUE(on_video(sink, kIdr()));
    ASSERT_TRUE(on_video(sink, picture(1)));
    const auto retired = delivery.ids;
    ASSERT_EQ(sent.size(), 2u); // ready, focus
    // Restart: the old deliveries are invalidated and the window is whole again.
    ASSERT_TRUE(on_video(sink, p::encode(p::AvSinkStart{4, 1}).value()));
    ASSERT_FALSE(delivery.invalidations.empty());
    ASSERT_TRUE(on_video(sink, config()));
    ASSERT_EQ(sent.size(), 3u);
    EXPECT_EQ(sent.back(), p::encode_av_sink_ack(4).value());
    ASSERT_TRUE(on_video(sink, kIdr()));
    for (std::uint8_t tag = 2; tag <= 4; ++tag) { ASSERT_TRUE(on_video(sink, picture(tag))); }
    ASSERT_EQ(delivery.ids.size(), 6u);
    // Late completions of the retired session's pictures send nothing.
    for (const auto& id : retired) { ASSERT_TRUE(sink.complete_av_delivery(id, {})); }
    EXPECT_EQ(sent.size(), 3u);
    // The new session's four pictures each earn exactly one ACK for session 4,
    // sent by their own completion, and a duplicate completion earns nothing.
    for (std::size_t i = 2; i < 6; ++i) {
        EXPECT_EQ(delivery.ids[i].session_id, 4);
        const auto before = sent.size();
        ASSERT_TRUE(sink.complete_av_delivery(delivery.ids[i], {}));
        ASSERT_EQ(sent.size(), before + 1) << i;
        EXPECT_EQ(sent.back(), p::encode_av_sink_ack(4).value()) << i;
        ASSERT_TRUE(sink.complete_av_delivery(delivery.ids[i], {}));
        EXPECT_EQ(sent.size(), before + 1) << i;
    }
}
