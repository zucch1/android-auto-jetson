// SPDX-License-Identifier: GPL-3.0-or-later
#include "harness.hpp"
#include "../session/Fakes.hpp"
#include "../../src/transport/tls_adapter/TlsRecordCodec.hpp"
#include <aa/config/VideoProfiles.hpp>
#include <aa/ipc/TestVideoUiConfig.hpp>
#include <aa/transport/UsbByteTransport.hpp>
#include <gtest/gtest.h>
#include <algorithm>
#include <functional>
#include <thread>

namespace {
namespace tr = aa::transport;
namespace p = aa::protocol;
using Bytes = std::vector<std::byte>;
using Clock = aa::core::Deadline::Clock;
using Codec = tr::tls_adapter::TlsRecordCodec;
using namespace std::chrono_literals;

// Real USB byte framing, with a checkpoint between accepted partial writes.
class CheckpointEndpoint final : public tr::ByteEndpoint {
public:
    Bytes inbound, outbound;
    std::size_t chunk = 65536;
    std::function<void()> checkpoint, during_read;
    void set_io_checkpoint(std::function<void()> value) override { checkpoint = std::move(value); }
    Clock::time_point deadline{};
    aa::core::Result<void> open() override { return {}; }
    void set_io_deadline(Clock::time_point value) noexcept override { deadline = value; }
    aa::core::Result<std::size_t> read(std::span<std::byte> buffer,
                                     const aa::core::CancellationToken& token) override {
        const auto installed = token;
        if (during_read) during_read();
        EXPECT_EQ(token, installed);
        if (token.stop_requested()) return aa::Error{aa::ErrorCode::cancelled};
        const auto size = std::min(buffer.size(), inbound.size());
        std::copy_n(inbound.begin(), size, buffer.begin());
        inbound.erase(inbound.begin(), inbound.begin() + static_cast<std::ptrdiff_t>(size));
        return size;
    }
    aa::core::Result<std::size_t> write(std::span<const std::byte> data,
                                      const aa::core::CancellationToken& token) override {
        if (token.stop_requested()) return aa::Error{aa::ErrorCode::cancelled};
        const auto size = std::min(chunk, data.size());
        outbound.insert(outbound.end(), data.begin(), data.begin() + static_cast<std::ptrdiff_t>(size));
        if (checkpoint) checkpoint();
        return size;
    }
    void close() noexcept override {}
};

class WiredIdrIo : public ::testing::Test {
protected:
    using UiEvent = aa::channels::AvSink::UiConfigEvent;
    using Command = aa::ipc::TestVideoUiCommand;
    std::vector<std::pair<UiEvent, p::VideoUiConfig>> updates;
    aa::session::test::MapTrustStore trust;
    aa::session::SteadyClock clock;
    wiredtest::CaptureSink capture;
    aa::diagnostics::Diagnostics diagnostics{capture};
    std::unique_ptr<tr::UsbByteTransport> transport;
    CheckpointEndpoint* endpoint{};
    std::optional<aa::config::ScreenInsets> startup_margins;
    // The session offers the default profiles; declare exactly that offer.
    aa::config::ContentMargins margins{{}, {aa::config::offer_extents(aa::config::default_video_profiles())}};
    aa::app::WiredSession session;
    wiredtest::RecordingSink sink;
    wiredtest::RecordingSink sensor_sink;
    // The phone's end of the current link; connect() starts a fresh one.
    std::unique_ptr<Codec> phone = new_phone();
    tr::FrameStreamParser parser;
    tr::MessageReassembler messages{phone.get(), tr::PlaintextAfterHandshake::allow};
    std::vector<p::SensorKind> advertised_sensors;
    std::optional<aa::config::Screen> advertised;  // by the link's discovery
    static std::unique_ptr<Codec> new_phone() {
        return std::make_unique<Codec>(
            aa::tls::Policy{[] { return true; }, aa::tls::Mode::encryption_only_compatibility}, Codec::Role::server);
    }

    explicit WiredIdrIo(bool enable_ui_config = false, bool live_margins = false,
                        std::optional<std::uint32_t> theme = std::nullopt)
        : session({trust, clock, diagnostics}, session_config(enable_ui_config, live_margins)),
          screen_theme(theme) {}
    // An operator --screen-theme advertised at session start (#343).
    std::optional<std::uint32_t> screen_theme;

    aa::app::WiredSessionConfig session_config(bool enable_ui_config, bool live_margins) {
        aa::app::WiredSessionConfig config;
        if (live_margins) config.content_margins = &margins;
        if (enable_ui_config) {
            config.on_video_ui_config = [this](UiEvent event, const p::VideoUiConfig& update) {
                updates.emplace_back(event, update);
            };
        }
        return config;
    }

    aa::core::Result<void> command(Command value, bool pressed = true) {
        return session.submit_input(aa::ipc::KeyEvent{static_cast<std::int32_t>(value), pressed});
    }

    std::vector<tr::Message> drain() {
        std::vector<tr::Message> result;
        auto frames = parser.feed(endpoint->outbound);
        endpoint->outbound.clear();
        EXPECT_TRUE(frames);
        if (!frames) return result;
        for (const auto& frame : frames.value()) {
            auto message = messages.push(frame);
            EXPECT_TRUE(message) << aa::to_string(message.error().code());
            if (message && message.value()) result.push_back(std::move(*message.value()));
        }
        return result;
    }
    void enqueue(std::uint8_t channel, Bytes payload, bool encrypted = true) {
        auto frames = tr::encode_message({channel, tr::MessageKind::specific, std::move(payload)},
            encrypted ? tr::Encryption::encrypted : tr::Encryption::plain, encrypted ? phone.get() : nullptr);
        ASSERT_TRUE(frames);
        for (const auto& frame : frames.value())
            endpoint->inbound.insert(endpoint->inbound.end(), frame.begin(), frame.end());
    }
    void receive(std::uint8_t channel, Bytes payload, bool encrypted = true) {
        enqueue(channel, std::move(payload), encrypted);
        ASSERT_TRUE(session.poll_transport());
    }
    // Links the session no longer uses; the lifecycle never reuses one.
    std::vector<std::unique_ptr<tr::UsbByteTransport>> retired;
    void new_transport() {
        auto owned = std::make_unique<CheckpointEndpoint>();
        endpoint = owned.get();
        auto made = tr::UsbByteTransport::over_endpoint(std::move(owned));
        ASSERT_TRUE(made);
        if (transport) retired.push_back(std::move(transport));
        transport = std::move(made).value();
    }
    void SetUp() override {
        new_transport();
        const aa::trust::PhoneIdentity identity{"idr-io-synthetic"};
        trust.set(identity, aa::trust::Decision::approved);
        auto services = wiredtest::golden_services();
        services.emplace_back(p::ServiceKey{105}, p::ChannelRole::sensors,
                              p::SensorConfiguration{{p::SensorKind::night_mode}});
        std::get<p::VideoConfiguration>(services.front().configuration).screen.theme = screen_theme;
        ASSERT_TRUE(session.configure(services));
        ASSERT_TRUE(session.register_sink(p::ChannelRole::sensors, sensor_sink));
        ASSERT_TRUE(session.register_av_sink(p::ChannelRole::video, sink));
        connect(identity);
    }
    // Attaches the transport as a new link and brings it up to projecting.
    void connect(const aa::trust::PhoneIdentity& identity, const std::function<void()>& before_discovery = {}) {
        if (session.authenticated()) {
            // A second link (an in-session USB reconnect): a fresh phone end.
            ASSERT_TRUE(session.apply(aa::session::Event::link_lost));
            new_transport();
            phone = new_phone();
            parser = tr::FrameStreamParser{};
            messages = tr::MessageReassembler{phone.get(), tr::PlaintextAfterHandshake::allow};
        }
        session.attach_transport(transport.get());
        session.attach_cipher(std::make_unique<Codec>(
            aa::tls::Policy{[] { return true; }, aa::tls::Mode::encryption_only_compatibility}, Codec::Role::client));
        if (session.state() == aa::session::State::reconnecting) {
            ASSERT_TRUE(session.apply(aa::session::Event::reconnect));
        } else {
            ASSERT_TRUE(session.apply(aa::session::Event::start_discovery));
            ASSERT_TRUE(session.phone_discovered(identity));
        }
        ASSERT_TRUE(session.apply(aa::session::Event::transport_ready));
        receive(0, p::encode(p::VersionResponse{1, 6, 0}).value(), false);
        for (unsigned round = 0; round < 16 && !session.authenticated(); ++round) {
            for (const auto& message : drain()) {
                auto ssl = p::decode_encapsulated_ssl(message.payload);
                if (ssl) phone->give_handshake(ssl.value().bytes);
            }
            ASSERT_TRUE(phone->step_handshake());
            auto output = phone->take_handshake();
            if (!output.empty()) receive(0, p::encode(p::EncapsulatedSsl{std::move(output)}).value(), false);
        }
        ASSERT_TRUE(session.authenticated());
        ASSERT_TRUE(phone->is_active());
        (void)drain();
        if (before_discovery) before_discovery();
        ASSERT_TRUE(session.announce_services());
        auto discovery_messages = drain();
        ASSERT_EQ(discovery_messages.size(), 1U);
        const auto discovery = p::decode_service_discovery_response(discovery_messages.front().payload);
        ASSERT_TRUE(discovery);
        advertised_sensors.clear();
        for (const auto& descriptor : discovery.value().services) {
            if (const auto* sensors = std::get_if<p::SensorConfiguration>(&descriptor.configuration)) {
                advertised_sensors = sensors->kinds;
            }
            if (const auto* video = std::get_if<p::VideoConfiguration>(&descriptor.configuration)) {
                startup_margins = video->screen.margins;
                advertised = video->screen;
            }
        }
        receive(99, p::encode(p::AvSinkSetup{p::AvSinkCodec::h264}).value());
        (void)drain();
        receive(99, p::encode(p::AvSinkStart{7, 0}).value());
        (void)drain();
        ASSERT_TRUE(session.apply(aa::session::Event::negotiation_succeeded));
        ASSERT_TRUE(session.video_projecting());
    }
};

class WiredUiConfigIo : public WiredIdrIo {
protected:
    WiredUiConfigIo() : WiredIdrIo(true) {}
};

class WiredUiConfigThemedIo : public WiredIdrIo {
protected:
    WiredUiConfigThemedIo() : WiredIdrIo(true, false, 2) {}
};

class WiredContentMarginsIo : public WiredIdrIo {
protected:
    WiredContentMarginsIo() : WiredIdrIo(false, true) {
        const auto outcome = margins.set({{1280, 720}, {0, 0, 854, 0}},
                                         aa::config::ContentMargins::Clock::now());
        EXPECT_EQ(outcome.value(), aa::config::ContentMargins::Outcome::next_session);
    }
};

TEST_F(WiredUiConfigThemedIo, LiveUiConfigNeverCarriesTheAdvertisedTheme) {
    // #343: a session that advertised ui_theme at start still sends live
    // UpdateUiConfig messages without it.
    ASSERT_TRUE(command(Command::half));
    const auto outbound = drain();
    ASSERT_EQ(outbound.size(), 1U);
    EXPECT_EQ(outbound[0].payload,
              p::encode(p::VideoUiConfig{aa::config::ScreenInsets{0, 0, 640, 0}, {}, {}, {}}).value());
    const auto refused = command(Command::night);
    ASSERT_FALSE(refused);
    EXPECT_EQ(refused.error().code(), aa::ErrorCode::channel_unsupported_capability);
    EXPECT_TRUE(drain().empty());
}

TEST_F(WiredContentMarginsIo, SendsOnlyMarginsAndAcceptsEncryptedPhoneEcho) {
    using Margins = aa::config::ContentMargins;
    const auto profile = session.selected_video_profile();
    EXPECT_EQ(startup_margins, (aa::config::ScreenInsets{0, 0, 854, 0}));
    session.service_content_margins();
    EXPECT_EQ(margins.status(Margins::Clock::now()).effective->margins.left, 854U);
    const Margins::Geometry half{{1280, 720}, {10, 20, 640, 0}};
    EXPECT_EQ(margins.set(half, Margins::Clock::now()).value(), Margins::Outcome::pending);
    session.service_content_margins();
    session.service_content_margins();
    auto outbound = drain();
    ASSERT_EQ(outbound.size(), 1U);
    EXPECT_EQ(outbound[0].channel, 99U);
    EXPECT_EQ(outbound[0].payload, p::encode(p::VideoUiConfig{half.margins, {}, {}, {}}).value());
    outbound[0].payload[1] = std::byte{0x0a};
    receive(99, std::move(outbound[0].payload));
    const auto status = margins.status(Margins::Clock::now());
    EXPECT_EQ(status.outcome, Margins::Outcome::applied_live);
    EXPECT_EQ(status.effective, half);
    EXPECT_EQ(session.selected_video_profile(), profile);

    receive(99, p::encode(p::AvSinkStop{}).value());
    EXPECT_EQ(margins.status(Margins::Clock::now()).effective, std::nullopt);
    receive(99, p::encode(p::AvSinkStart{8, 0}).value());
    session.service_content_margins();
    const auto restarted = margins.status(Margins::Clock::now());
    EXPECT_EQ(restarted.outcome, Margins::Outcome::applied_live);
    EXPECT_EQ(restarted.effective, half);
}

TEST_F(WiredContentMarginsIo, LiveInsetsGoOutAloneAndTheEchoConfirmsThem) {
    // Apply now (#221): content and stable insets only, never margins or a theme.
    using Result = aa::app::WiredSession::LiveInsetsResult;
    const auto profile = session.selected_video_profile();
    ASSERT_TRUE(profile.has_value());
    const aa::config::ScreenExtent stream{profile->width, profile->height};
    const aa::config::ScreenInsets content{0, 0, 200, 0};
    const aa::config::ScreenInsets stable{10, 0, 0, 0};
    session.queue_live_insets({1, stream, content, stable});
    session.service_content_margins();
    auto outbound = drain();
    ASSERT_EQ(outbound.size(), 1U);
    EXPECT_EQ(outbound[0].channel, 99U);
    EXPECT_EQ(outbound[0].payload, p::encode(p::VideoUiConfig{{}, content, stable, {}}).value());
    const auto now = std::chrono::steady_clock::now();
    EXPECT_EQ(session.take_live_insets_result(now), std::nullopt);
    // The phone echoes its whole UiConfig, margins included. encode() frames
    // a 0x8009 request; turn it into the phone's 0x800A reply.
    auto reply = p::encode(p::VideoUiConfig{aa::config::ScreenInsets{0, 0, 854, 0}, content, stable, {}}).value();
    reply[1] = std::byte{0x0a};
    receive(99, std::move(reply));
    EXPECT_EQ(session.take_live_insets_result(now), (Result{1, true}));
    EXPECT_EQ(session.take_live_insets_result(now), std::nullopt);

    // Zero insets match an echo that leaves them out; no echo times out.
    session.queue_live_insets({2, stream, {}, {}});
    session.service_content_margins();
    ASSERT_EQ(drain().size(), 1U);
    EXPECT_EQ(session.take_live_insets_result(now + aa::app::WiredSession::kLiveInsetsTimeout + std::chrono::seconds{1}),
              (Result{2, false}));
    session.queue_live_insets({3, stream, {}, {}});
    session.service_content_margins();
    ASSERT_EQ(drain().size(), 1U);
    // A newer request replaces an unconfirmed one, which fails: an echo
    // answers only the request in flight (review of #356 P1-1).
    session.queue_live_insets({4, stream, {}, {}});
    session.service_content_margins();
    ASSERT_EQ(drain().size(), 1U);
    EXPECT_EQ(session.take_live_insets_result(now), (Result{3, false}));
    auto bare = p::encode(p::VideoUiConfig{aa::config::ScreenInsets{0, 0, 854, 0}, {}, {}, {}}).value();
    bare[1] = std::byte{0x0a};
    receive(99, std::move(bare));
    EXPECT_EQ(session.take_live_insets_result(std::chrono::steady_clock::now()), (Result{4, true}));

    // Review of #356 P1-2: insets checked for another stream than the one
    // running fail unsent, and so do insets that break the screen rules on
    // the running stream (here wider than its 1280 px).
    session.queue_live_insets({5, {800, 480}, content, stable});
    session.service_content_margins();
    EXPECT_TRUE(drain().empty());
    EXPECT_EQ(session.take_live_insets_result(now), (Result{5, false}));
    session.queue_live_insets({6, stream, {0, 0, 1280, 0}, {}});
    session.service_content_margins();
    EXPECT_TRUE(drain().empty());
    EXPECT_EQ(session.take_live_insets_result(now), (Result{6, false}));

    // Without projecting video the send fails at once.
    receive(99, p::encode(p::AvSinkStop{}).value());
    session.queue_live_insets({7, stream, content, stable});
    session.service_content_margins();
    EXPECT_TRUE(drain().empty());
    EXPECT_EQ(session.take_live_insets_result(std::chrono::steady_clock::now()), (Result{7, false}));
}

TEST_F(WiredIdrIo, LocationIsOptInAtDiscoveryOnEachUsbLink) {
    EXPECT_EQ(advertised_sensors, std::vector{p::SensorKind::night_mode});
    bool sharing = false;
    session.set_location_offer([&] { return sharing; });
    connect(aa::trust::PhoneIdentity{"idr-io-synthetic"}, [&] { sharing = true; });
    EXPECT_EQ(advertised_sensors, (std::vector{p::SensorKind::night_mode, p::SensorKind::location}));
    sharing = false;
    connect(aa::trust::PhoneIdentity{"idr-io-synthetic"});
    EXPECT_EQ(advertised_sensors, std::vector{p::SensorKind::night_mode});
}

TEST_F(WiredIdrIo, ANewLinkAdvertisesTheLatestDiscoveryInsets) {
    // #361: an in-session relink advertises the latest live insets the
    // supervisor gave, fixed when its service discovery goes out.
    ASSERT_TRUE(advertised);
    const auto launch = *advertised;
    using Advertised = aa::app::WiredSession::AdvertisedInsets;
    EXPECT_EQ(session.link_advertised_insets(), (Advertised{launch.content_insets, launch.stable_content_insets}));
    const aa::config::ScreenInsets content{0, 0, 200, 0};
    const aa::config::ScreenInsets stable{10, 0, 0, 0};
    // Wider than the screen: refused, and nothing changes.
    EXPECT_FALSE(session.set_discovery_insets(4, {0, 0, 5000, 0}, {}));
    EXPECT_TRUE(session.set_discovery_insets(5, content, stable));
    EXPECT_EQ(session.link_advertised_insets(), (Advertised{launch.content_insets, launch.stable_content_insets}));
    connect(aa::trust::PhoneIdentity{"idr-io-synthetic"}, [&] {
        // Attached, discovery not sent yet: nothing advertised (#367).
        EXPECT_EQ(session.link_advertised_insets(), std::nullopt);
    });
    EXPECT_EQ(session.link_advertised_insets(), (Advertised{content, stable}));
    ASSERT_TRUE(advertised);
    auto expected = launch;
    expected.content_insets = content;
    expected.stable_content_insets = stable;
    EXPECT_EQ(*advertised, expected);  // only the insets differ
    // A later request is for the link after this one.
    EXPECT_TRUE(session.set_discovery_insets(6, {}, {}));
    EXPECT_EQ(session.link_advertised_insets(), (Advertised{content, stable}));
    // #367 round 3: a repeat discovery on this link re-sends its first
    // screen, not the newer target the supervisor was never told about.
    unsigned peeks = 0;
    session.set_before_discovery([&] { ++peeks; });
    ASSERT_TRUE(session.announce_services());
    auto again = drain();
    ASSERT_EQ(again.size(), 1U);
    const auto repeat = p::decode_service_discovery_response(again.front().payload);
    ASSERT_TRUE(repeat);
    bool found = false;
    for (const auto& descriptor : repeat.value().services) {
        if (const auto* video = std::get_if<p::VideoConfiguration>(&descriptor.configuration)) {
            EXPECT_EQ(video->screen, expected);
            found = true;
        }
    }
    EXPECT_TRUE(found);
    EXPECT_EQ(peeks, 0U);
    EXPECT_EQ(session.link_advertised_insets(), (Advertised{content, stable}));
}

TEST_F(WiredIdrIo, ARequestReceivedDuringTheRelinkReachesItsDiscovery) {
    // #367 live A26 check: a request that reached the worker while the link
    // was down is advertised by the new link, not the previous target.
    ASSERT_TRUE(advertised);
    using Advertised = aa::app::WiredSession::AdvertisedInsets;
    const aa::config::ScreenInsets older{0, 0, 200, 0};
    const aa::config::ScreenInsets latest{0, 0, 100, 0};
    EXPECT_TRUE(session.set_discovery_insets(5, older, {}));
    // The worker's handoff mailbox, peeked just before discovery is built.
    std::optional<aa::config::ScreenInsets> mailbox;
    unsigned peeks = 0;
    session.set_before_discovery([&] {
        ++peeks;
        if (mailbox) {
            EXPECT_TRUE(session.set_discovery_insets(6, *mailbox, {}));
        }
    });
    connect(aa::trust::PhoneIdentity{"idr-io-synthetic"}, [&] {
        mailbox = latest;  // arrives after the attach, before discovery
    });
    EXPECT_EQ(peeks, 1U);
    EXPECT_EQ(session.link_advertised_insets(), (Advertised{latest, aa::config::ScreenInsets{}}));
    ASSERT_TRUE(advertised);
    EXPECT_EQ(advertised->content_insets, latest);

    // Without the hook, a request accepted after the attach still counts:
    // the screen is built when discovery goes out.
    session.set_before_discovery({});
    connect(aa::trust::PhoneIdentity{"idr-io-synthetic"}, [&] {
        EXPECT_TRUE(session.set_discovery_insets(7, older, {}));
    });
    EXPECT_EQ(session.link_advertised_insets(), (Advertised{older, aa::config::ScreenInsets{}}));
}

TEST_F(WiredContentMarginsIo, ContentMarginsDoNotAskForDiscoveryInsets) {
    // Content margins own the screen: the hook is not consulted.
    unsigned peeks = 0;
    session.set_before_discovery([&] { ++peeks; });
    connect(aa::trust::PhoneIdentity{"idr-io-synthetic"});
    EXPECT_EQ(peeks, 0U);
}

TEST_F(WiredContentMarginsIo, ContentMarginsOwnTheDiscoveryScreen) {
    EXPECT_FALSE(session.set_discovery_insets(1, {}, {}));
}

TEST_F(WiredIdrIo, RuntimeUiConfigCommandIsOptIn) {
    EXPECT_FALSE(command(Command::half));
    EXPECT_TRUE(drain().empty());
}

TEST_F(WiredUiConfigIo, CommandsSendOverLiveVideoChannelAndObservePeerUpdate) {
    EXPECT_FALSE(command(Command::half, false));
    EXPECT_TRUE(drain().empty());
    const auto profile = session.selected_video_profile();
    // ui_theme is never sent (#343): every update carries margins only.
    const auto send = [&](Command key, unsigned left) {
        ASSERT_TRUE(command(key));
        auto messages_out = drain();
        ASSERT_EQ(messages_out.size(), 1U);
        EXPECT_EQ(messages_out[0].channel, 99U);
        auto& payload = messages_out[0].payload;
        ASSERT_GE(payload.size(), 2U);
        EXPECT_EQ(payload[1], std::byte{0x09});
        payload[1] = std::byte{0x0a};
        const p::VideoUiConfig expected{aa::config::ScreenInsets{0, 0, left, 0}, {}, {}, {}};
        ASSERT_EQ(updates.back(), std::make_pair(UiEvent::sent, expected));
        receive(99, std::move(payload));
        EXPECT_EQ(updates.back(), std::make_pair(UiEvent::peer_update, expected));
        EXPECT_EQ(session.selected_video_profile(), profile);
    };
    send(Command::full, 0);
    send(Command::half, 640);
    send(Command::third, 854);
    send(Command::full, 0);
    // The retired theme keys are refused and send nothing (#343).
    for (const auto retired : {Command::night, Command::day}) {
        const auto refused = command(retired);
        ASSERT_FALSE(refused);
        EXPECT_EQ(refused.error().code(), aa::ErrorCode::channel_unsupported_capability);
        EXPECT_TRUE(drain().empty());
    }
    send(Command::half, 640);
    receive(99, {std::byte{0x80}, std::byte{0x0a}});
    EXPECT_EQ(updates.back().first, UiEvent::malformed_peer_update);
    EXPECT_TRUE(session.video_projecting());

    receive(99, p::encode(p::AvSinkStop{}).value());
    EXPECT_EQ(updates.back().first, UiEvent::peer_stopped_video);
    EXPECT_FALSE(command(Command::third));
    EXPECT_TRUE(drain().empty());
    receive(99, p::encode(p::AvSinkStart{8, 0}).value());
    send(Command::full, 0);
    receive(0, {std::byte{0}, std::byte{15}, std::byte{8}, std::byte{3}});
    EXPECT_EQ(updates.back().first, UiEvent::peer_session_unsupported);
}

TEST_F(WiredIdrIo, HideFencesAnAlreadyQueuedFocusTransition) {
    bool queued = false;
    transport->set_io_checkpoint([&] {
        if (!session.outbound_in_progress() || queued) return;
        queued = true;
        EXPECT_TRUE(session.request_video_idr(true));
    });
    receive(0, {std::byte{0}, std::byte{18}, std::byte{8}, std::byte{1}});
    transport->set_io_checkpoint({});
    ASSERT_TRUE(queued);
    ASSERT_EQ(drain().size(), 1U);
    ASSERT_TRUE(session.set_screen_visible(false));
    ASSERT_TRUE(session.set_screen_visible(true));
    ASSERT_EQ(drain().size(), 2U);
    ASSERT_TRUE(session.service_pending_video_idr());
    EXPECT_TRUE(drain().empty());
}

TEST_F(WiredIdrIo, RecoveryDuringResponseWritePreservesTlsAndPartialFrameOrder) {
    for (const auto chunk : {std::size_t{65536}, std::size_t{3}}) {
        SCOPED_TRACE(chunk);
        endpoint->chunk = chunk;
        bool requested = false;
        transport->set_io_checkpoint([&] {
            if (!session.outbound_in_progress()) return;
            if (chunk == 3 && endpoint->outbound.empty()) return;
            EXPECT_TRUE(session.outbound_in_progress());
            if (requested) return;
            requested = true;
            // Becomes pending only after the unrelated response was encoded and
            // bytes accepted. Repeated automatic/external requests coalesce.
            const auto before = endpoint->outbound.size();
            EXPECT_TRUE(session.request_video_idr());
            EXPECT_TRUE(session.request_video_idr(true));
            EXPECT_TRUE(session.service_pending_video_idr());
            EXPECT_EQ(endpoint->outbound.size(), before);
        });
        receive(0, {std::byte{0}, std::byte{18}, std::byte{8}, std::byte{1}});
        EXPECT_TRUE(requested);
        transport->set_io_checkpoint({});
        auto replies = drain();
        ASSERT_EQ(replies.size(), 1U);
        EXPECT_EQ(replies[0].payload,
            p::encode(p::AudioFocusNotification{p::AudioFocusState::gain, false}).value());
        EXPECT_FALSE(session.outbound_in_progress());
        ASSERT_TRUE(session.service_pending_video_idr());
        auto recovery = drain();
        ASSERT_EQ(recovery.size(), 2U);
        EXPECT_EQ(recovery[0].payload, p::encode(p::VideoFocusNotification{p::VideoFocusMode::native, true}).value());
        EXPECT_EQ(recovery[1].payload, p::encode(p::VideoFocusNotification{p::VideoFocusMode::projected, true}).value());
        ASSERT_TRUE(session.service_pending_video_idr());
        EXPECT_TRUE(drain().empty());

        requested = false;
        transport->set_io_checkpoint([&] {
            if (!session.outbound_in_progress()) return;
            EXPECT_TRUE(session.outbound_in_progress());
            requested = true;
            EXPECT_TRUE(session.request_video_idr());
            EXPECT_TRUE(session.service_pending_video_idr());
        });
        const Bytes large(40000, std::byte{0x42});
        ASSERT_TRUE(session.send_channel_payload(p::ChannelRole::video, large));
        transport->set_io_checkpoint({});
        EXPECT_TRUE(requested);
        auto multi = drain();
        ASSERT_EQ(multi.size(), 1U);
        EXPECT_EQ(multi[0].payload, large);
        ASSERT_TRUE(session.service_pending_video_idr());
        ASSERT_EQ(drain().size(), 1U);
    }
}

TEST_F(WiredIdrIo, SuccessfulIdleRecoveryRestoresReadContextAndLifecycleCancellation) {
    bool recovered = false;
    endpoint->during_read = [&] {
        if (recovered) return;
        recovered = true;
        const auto read_deadline = endpoint->deadline;
        EXPECT_EQ(read_deadline, Clock::time_point::max());
        EXPECT_TRUE(session.request_video_idr(true));
        EXPECT_EQ(endpoint->deadline, read_deadline);
        session.request_stop();
    };
    auto result = session.poll_transport();
    ASSERT_FALSE(result);
    EXPECT_TRUE(recovered);
    EXPECT_EQ(result.error().code(), aa::ErrorCode::cancelled);
    ASSERT_EQ(drain().size(), 2U);
}

// Observe the transport-installed token as well as the deadline. Deliberate
// non-recovery nested sends exercise general I/O scoping, including early exits.
class ContextTransport final : public tr::Transport {
public:
    Clock::time_point deadline{};
    aa::core::CancellationToken token;
    std::function<aa::core::Result<void>()> on_send;
    std::function<void()> on_read;
    bool fail_open = false;
    aa::core::Result<void> open(aa::core::CancellationToken value) override {
        token = value;
        if (fail_open) { fail_open = false; return aa::Error{aa::ErrorCode::transport_io}; }
        return {};
    }
    void set_io_deadline(Clock::time_point value) noexcept override { deadline = value; }
    tr::Kind kind() const noexcept override { return tr::Kind::tcp; }
    aa::core::Result<void> send(std::span<const std::byte>) override { return on_send(); }
    aa::core::Result<Bytes> receive() override { on_read(); return aa::Error{aa::ErrorCode::cancelled}; }
    void close() noexcept override {}
};

TEST(WiredIdrContext, NestedWritesRestoreImmediateContextOnSuccessAndEarlyError) {
    for (const int early_error : {0, 1, 2}) {
        SCOPED_TRACE(early_error);
        aa::session::test::MapTrustStore trust;
        aa::session::SteadyClock clock;
        wiredtest::CaptureSink capture;
        aa::diagnostics::Diagnostics diagnostics{capture};
        ContextTransport transport;
        aa::app::WiredSession session{{trust, clock, diagnostics}};
        session.attach_transport(&transport);
        unsigned depth = 0;
        transport.on_read = [&] {
            const auto read_token = transport.token;
            const auto read_deadline = transport.deadline;
            transport.on_send = [&]() -> aa::core::Result<void> {
                if (depth++ == 0) {
                    const auto outer_token = transport.token;
                    const auto outer_deadline = transport.deadline;
                    EXPECT_NE(outer_token, read_token);
                    EXPECT_LT(outer_deadline, read_deadline);
                    transport.fail_open = early_error == 2;
                    const auto nested = session.send_version_request(1, 6);
                    EXPECT_EQ(nested.has_value(), !early_error);
                    EXPECT_EQ(transport.token, outer_token);
                    EXPECT_EQ(transport.deadline, outer_deadline);
                    return {};
                }
                EXPECT_NE(transport.token, read_token);
                if (early_error) return aa::Error{aa::ErrorCode::transport_io};
                return {};
            };
            EXPECT_TRUE(session.send_version_request(1, 6));
            EXPECT_EQ(transport.token, read_token);
            EXPECT_EQ(transport.deadline, read_deadline);
            session.request_stop();
            EXPECT_TRUE(transport.token.stop_requested());
        };
        EXPECT_FALSE(session.poll_transport());
        EXPECT_EQ(depth, early_error == 2 ? 1U : 2U);
    }
}

TEST(WiredIdrContext, ResumedOuterWriteKeepsItsOwnTimeoutAfterNestedError) {
    aa::session::test::MapTrustStore trust;
    aa::session::SteadyClock clock;
    wiredtest::CaptureSink capture;
    aa::diagnostics::Diagnostics diagnostics{capture};
    ContextTransport transport;
    aa::app::WiredSession session{{trust, clock, diagnostics}};
    session.attach_transport(&transport);
    unsigned depth = 0;
    transport.on_send = [&]() -> aa::core::Result<void> {
        if (depth++ != 0) return aa::Error{aa::ErrorCode::transport_io};
        const auto original_token = transport.token;
        const auto original_deadline = transport.deadline;
        EXPECT_FALSE(session.send_version_request(1, 6));
        EXPECT_EQ(transport.token, original_token);
        EXPECT_EQ(transport.deadline, original_deadline);
        // Mimic a transport wait: only the installed context can wake it.
        const auto watchdog = Clock::now() + 6s;
        while (!transport.token.stop_requested() && Clock::now() < watchdog)
            std::this_thread::sleep_for(1ms);
        EXPECT_TRUE(transport.token.stop_requested());
        return aa::Error{aa::ErrorCode::cancelled};
    };
    transport.on_read = [&] {
        const auto read_token = transport.token;
        const auto read_deadline = transport.deadline;
        const auto start = Clock::now();
        auto result = session.send_version_request(1, 6);
        ASSERT_FALSE(result);
        EXPECT_EQ(result.error().code(), aa::ErrorCode::timeout);
        EXPECT_LT(Clock::now() - start, 5500ms);
        EXPECT_EQ(transport.token, read_token);
        EXPECT_EQ(transport.deadline, read_deadline);
    };
    EXPECT_FALSE(session.poll_transport());
}
} // namespace
