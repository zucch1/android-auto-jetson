// SPDX-License-Identifier: GPL-3.0-or-later
#include "../../tools/wired-receiver/VideoOutlet.hpp"
#include "../../tools/wireless-receiver/AudioBaseline.hpp"
#include "../../tools/wireless-receiver/ManagedVideo.hpp"
#include "../../tools/wireless-receiver/ScreenBaseline.hpp"
#include "../../tools/wireless-receiver/WiredWorker.hpp"

#include "../../tools/media_playout_options.hpp"
#include "../dbus/fakes.hpp"
#include <aa/ipc/VideoSettings.hpp>
#include <aa/channels/SensorSink.hpp>
#include <aa/ipc/RuntimeSettings.hpp>
#include <aa/ipc/InputChannel.hpp>
#include <aa/ipc/VideoChannel.hpp>

#include <array>
#include <fstream>
#include <future>
#include <iterator>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <gtest/gtest.h>
#include <poll.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

namespace {
// While set, no child can be reaped: a SIGKILLed worker the kernel still holds
// in a USB reset (#520). A blocking wait gives up after 3 s, so code that uses
// one fails its test instead of hanging it.
std::atomic<bool> hold_reaping{false};
} // namespace

extern "C" pid_t waitpid(pid_t pid, int* status, int options) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds{3};
    while (hold_reaping.load()) {
        if ((options & WNOHANG) != 0) return 0;
        if (std::chrono::steady_clock::now() >= until) break;
        std::this_thread::sleep_for(std::chrono::milliseconds{5});
    }
    return static_cast<pid_t>(::syscall(SYS_wait4, pid, status, options, nullptr));
}

namespace {

struct HeldReaping final {
    HeldReaping() { hold_reaping.store(true); }
    ~HeldReaping() { release(); }
    void release() { hold_reaping.store(false); }
};

namespace wr = aa::wireless_receiver;
namespace wired_rx = aa::wired_receiver;
using namespace std::chrono_literals;

struct Scratch final {
    Scratch() {
        char name[] = "/tmp/aa-wired-worker-XXXXXX";
        if (const auto* directory = ::mkdtemp(name)) path = directory;
    }
    ~Scratch() {
        if (!path.empty()) {
            std::error_code error;
            std::filesystem::remove_all(path, error);
        }
    }
    std::filesystem::path path;
};

std::vector<std::byte> to_bytes(std::initializer_list<std::uint8_t> values) {
    std::vector<std::byte> out;
    out.reserve(values.size());
    for (const auto v : values) out.push_back(static_cast<std::byte>(v));
    return out;
}

aa::core::Result<aa::ipc::ReceiveStatus> receive_complete(aa::ipc::VideoConsumer& consumer,
                                                          int max_steps = 64) {
    for (int i = 0; i < max_steps; ++i) {
        auto step = consumer.receive(aa::core::Milliseconds{2000});
        if (!step) return step;
        if (step.value() == aa::ipc::ReceiveStatus::complete) return step;
    }
    return aa::Error{aa::ErrorCode::timeout};
}

// Bounded helper that connects a VideoConsumer while polling ManagedVideoBroker.
// Exits promptly with the connector's error if admission fails instead of spinning.
aa::core::Result<aa::ipc::VideoConsumer> connect_broker_consumer(
    const aa::ipc::VideoSocketPath& video_path, aa::ipc::VideoServer& server,
    wr::ManagedVideoBroker& broker,
    aa::ipc::NegotiatedLimits client_limits = {},
    std::chrono::milliseconds limit = 5s) {
    const auto before = broker.generation();
    aa::core::Result<aa::ipc::VideoConsumer> consumer{aa::Error{aa::ErrorCode::timeout}};
    std::atomic<bool> connector_done{false};
    std::thread connector([&] {
        consumer = aa::ipc::connect_video_consumer(
            video_path, {client_limits, aa::ipc::current_uid(), aa::core::Milliseconds{2000}});
        connector_done.store(true, std::memory_order_release);
    });
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (broker.generation() == before && !connector_done.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < deadline) {
        if (!broker.has_pending_handshake(server)) {
            pollfd pfd{server.native_handle(), POLLIN, 0};
            (void)::poll(&pfd, 1, 20);
        } else {
            std::this_thread::yield();
        }
        (void)broker.poll(server);
    }
    if (broker.generation() == before) {
        (void)broker.poll(server);
    }
    connector.join();
    if (!consumer) return consumer;
    if (broker.generation() == before) return aa::Error{aa::ErrorCode::timeout};
    return consumer;
}

std::vector<std::byte> make_fragmented_idr(std::size_t total_bytes, std::uint8_t seed) {
    std::vector<std::byte> out(total_bytes);
    out[0] = std::byte{0x00};
    out[1] = std::byte{0x00};
    out[2] = std::byte{0x00};
    out[3] = std::byte{0x01};
    out[4] = std::byte{0x65};
    for (std::size_t i = 5; i < total_bytes; ++i) {
        out[i] = static_cast<std::byte>((i * 31U + seed) & 0xFFU);
    }
    return out;
}

TEST(ManagedWiredWorker, HandoffCarriesLiveInsetsAndForcedKeyframes) {
    // Apply now (#221): supervisor -> worker messages beside install/clear.
    int pair[2]{-1, -1};
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair), 0);
    const aa::config::LiveInsetsRequest request{7, {1280, 720}, {1, 2, 3, 4}, {5, 6, 7, 8}, 2,
                                                {9, 10, 11, 12}, {13, 14, 15, 16}, true};
    const auto values = aa::tools::to_video_handoff_insets(request);
    // The planned link survives the handoff, and the worker sends a request
    // only on that link (review of #356 round 5).
    EXPECT_EQ(aa::tools::from_video_handoff_insets(values).link, 2U);
    EXPECT_TRUE(aa::tools::live_insets_for_link(request, 2));
    EXPECT_FALSE(aa::tools::live_insets_for_link(request, 1));
    EXPECT_FALSE(aa::tools::live_insets_for_link(request, 3));
    EXPECT_EQ(aa::tools::from_video_handoff_insets(values).stream, request.stream);
    EXPECT_EQ(aa::tools::from_video_handoff_insets(values).id, 7U);
    EXPECT_EQ(aa::tools::from_video_handoff_insets(values).stable, request.stable);
    // #361: the insets a later link advertises.
    EXPECT_EQ(aa::tools::from_video_handoff_insets(values).discovery_content, request.discovery_content);
    EXPECT_EQ(aa::tools::from_video_handoff_insets(values).discovery_stable, request.discovery_stable);
    EXPECT_TRUE(aa::tools::from_video_handoff_insets(values).discovery_only);
    ASSERT_TRUE(aa::tools::send_video_handoff_insets(pair[0], values));
    ASSERT_TRUE(aa::tools::send_video_handoff_keyframe(pair[0]));
    ASSERT_TRUE(aa::tools::send_video_handoff_clear(pair[0]));
    auto insets = aa::tools::receive_video_handoff(pair[1], aa::core::Milliseconds{1000});
    ASSERT_TRUE(insets);
    EXPECT_EQ(insets.value().kind, aa::tools::VideoHandoffKind::insets);
    EXPECT_EQ(insets.value().insets, values);
    EXPECT_FALSE(insets.value().producer);
    auto keyframe = aa::tools::receive_video_handoff(pair[1], aa::core::Milliseconds{1000});
    ASSERT_TRUE(keyframe);
    EXPECT_EQ(keyframe.value().kind, aa::tools::VideoHandoffKind::keyframe);
    auto clear = aa::tools::receive_video_handoff(pair[1], aa::core::Milliseconds{1000});
    ASSERT_TRUE(clear);
    EXPECT_EQ(clear.value().kind, aa::tools::VideoHandoffKind::clear);
    // A packet of the insets size with another kind is refused.
    aa::tools::VideoHandoffInsetsPacket bogus{static_cast<std::uint32_t>(aa::tools::VideoHandoffKind::install), {}};
    ASSERT_TRUE(aa::tools::send_video_handoff_bytes(pair[0], &bogus, sizeof(bogus)));
    EXPECT_FALSE(aa::tools::receive_video_handoff(pair[1], aa::core::Milliseconds{1000}));
    ::close(pair[0]);
    ::close(pair[1]);
}

TEST(ManagedWiredWorker, LiveInsetsAnswersCarryTheRequestId) {
    // Review of #356 P1-1: the supervisor settles only the request in flight.
    using aa::tools::parse_live_insets_status;
    const auto applied = parse_live_insets_status(aa::tools::live_insets_status(42, true));
    ASSERT_TRUE(applied);
    EXPECT_EQ(applied->id, 42U);
    EXPECT_TRUE(applied->applied);
    const auto failed = parse_live_insets_status(aa::tools::live_insets_status(4294967295U, false));
    ASSERT_TRUE(failed);
    EXPECT_EQ(failed->id, 4294967295U);
    EXPECT_FALSE(failed->applied);
    EXPECT_LE(aa::tools::live_insets_status(4294967295U, false).size(), 32U);
    for (const char* bad : {"insets_applied", "insets_applied ", "insets_applied 1x", "insets_applied 4294967296",
                            "insets_failed  1", "link_reset", "link_reset 3", "800x480@30:h264"}) {
        EXPECT_FALSE(parse_live_insets_status(bad)) << bad;
    }
}

TEST(ManagedWiredWorker, LinkAdvertisementsCarryTheAdvertisedInsets) {
    // #361, #367 round 2: the insets themselves, "-" for none.
    using aa::tools::LinkAdvertised;
    using aa::tools::parse_link_advertised_status;
    const LinkAdvertised none{};
    const LinkAdvertised both{aa::config::ScreenInsets{0, 0, 200, 0}, aa::config::ScreenInsets{1, 2, 3, 4}};
    const LinkAdvertised widest{aa::config::ScreenInsets{4294967295U, 4294967295U, 4294967295U, 4294967295U},
                                aa::config::ScreenInsets{4294967295U, 4294967295U, 4294967295U, 4294967295U}};
    EXPECT_EQ(aa::tools::link_advertised_status(none), "link_advertised - -");
    EXPECT_EQ(aa::tools::link_advertised_status(both), "link_advertised 0,0,200,0 1,2,3,4");
    for (const auto& value : {none, both, widest}) {
        EXPECT_EQ(parse_link_advertised_status(aa::tools::link_advertised_status(value)), value);
    }
    EXPECT_LE(aa::tools::link_advertised_status(widest).size(), aa::tools::kWorkerStatusMax);
    for (const char* bad : {"link_reset", "link_advertised", "link_advertised -", "link_advertised - - -",
                            "link_advertised  - -", "link_advertised 1,2,3 -", "link_advertised 1,2,3,4,5 -",
                            "link_advertised 1,2,3,x -", "link_advertised 1,,3,4 -",
                            "link_advertised 4294967296,0,0,0 -", "link_advertised - 1,2,3,4 ",
                            "insets_applied 1"}) {
        EXPECT_FALSE(parse_link_advertised_status(bad)) << bad;
    }
}

TEST(ManagedWiredWorker, ScreenArgumentsCarryTheAdvertisedDescription) {
    std::vector<std::string> defaults;
    wr::append_screen_arguments(defaults, {});
    EXPECT_TRUE(defaults.empty());

    aa::config::Screen screen;
    screen.density = 240;
    screen.real_density = 210;
    screen.content_insets = aa::config::ScreenInsets{1, 2, 3, 4};
    std::vector<std::string> described;
    wr::append_screen_arguments(described, screen);
    EXPECT_EQ(described, (std::vector<std::string>{
        "--screen-density", "240", "--screen-real-density", "210",
        "--screen-content-insets-top", "1", "--screen-content-insets-bottom", "2",
        "--screen-content-insets-left", "3", "--screen-content-insets-right", "4"}));

    // Margins and stream margins carry the worker's experimental opt-in.
    aa::config::Screen margined;
    margined.width_margin = 160;
    margined.margins = aa::config::ScreenInsets{0, 0, 640, 0};
    std::vector<std::string> gated;
    wr::append_screen_arguments(gated, margined);
    EXPECT_EQ(gated, (std::vector<std::string>{
        "--screen-experimental-geometry", "--screen-width-margin", "160",
        "--screen-margins-top", "0", "--screen-margins-bottom", "0",
        "--screen-margins-left", "640", "--screen-margins-right", "0"}));
}

TEST(ManagedWiredWorker, PrivateLocationHandoffDropsExpiredFixAndCarriesWithdrawal) {
    int pair[2]{-1, -1};
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair), 0);
    aa::core::Location fix{aa::core::Location::now_ms(), 123, -456, 100, 0, {}, -7};
    ASSERT_TRUE(aa::tools::send_location(pair[0], true, fix));
    const auto event = aa::tools::receive_video_handoff(pair[1], aa::core::Milliseconds{1000});
    ASSERT_TRUE(event && event.value().location_provider && event.value().location);
    EXPECT_EQ(event.value().location->longitude_e7, -456);
    EXPECT_EQ(event.value().location->speed_mm_s, 0);
    EXPECT_FALSE(event.value().location->bearing_e6);
    EXPECT_EQ(event.value().location->altitude_cm, -7);
    fix.monotonic_ms -= 5000;
    ASSERT_TRUE(aa::tools::send_location(pair[0], true, fix));
    ASSERT_TRUE(aa::tools::send_location(pair[0], true, std::nullopt));
    ASSERT_TRUE(aa::tools::send_location(pair[0], false, std::nullopt));
    // An expired or missing sample preserves the declaration. Only withdrawal clears it.
    for (bool declared : {true, true, false}) {
        const auto clear = aa::tools::receive_video_handoff(pair[1], aa::core::Milliseconds{1000});
        ASSERT_TRUE(clear);
        EXPECT_EQ(clear.value().kind, aa::tools::VideoHandoffKind::location);
        EXPECT_FALSE(clear.value().location);
        EXPECT_EQ(clear.value().location_provider, declared);
    }
    ::close(pair[0]);
    ::close(pair[1]);
}

TEST(ManagedWiredWorker, ClearAndWithdrawalWaitForWorkerAndDiscardPeriodLimitedFix) {
    for (const bool withdraw : {false, true}) {
        int pair[2];
        ASSERT_EQ(::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair), 0);
        aa::ipc::test::FakePeerCredentials credentials;
        aa::ipc::test::RecordingEventSink events;
        aa::ipc::test::SequencePairingIds ids;
        aa::ipc::test::RecordingPhoneDirectory phones;
        aa::ipc::ProjectionPolicy policy;
        policy.clear_worker_location = [&](bool disable) {
            EXPECT_TRUE(aa::tools::clear_worker_location(pair[0], disable));
        };
        aa::ipc::ControlService service{{1000}, {credentials, events, ids, phones, nullptr, {}, {}, &policy}};
        const aa::ipc::BusName sender{":1.10"}, name{"org.custom.ConsumerA"};
        credentials.add_connection(sender, 1000);
        credentials.set_owner(name, sender);
        ASSERT_TRUE(service.register_consumer(sender, name));
        ASSERT_TRUE(service.set_location_provider(sender, true));

        aa::ipc::LocationSource worker;
        worker.set_provider(true);
        unsigned sent{};
        aa::channels::SensorSink sink{aa::input::CapabilityDescriptor::bench_defaults(),
            [&](std::vector<std::byte>) -> aa::core::Result<void> { ++sent; return {}; }};
        ASSERT_TRUE(sink.offer_location(worker.declared()));
        // Subscribe to location with a 1000 ms minimum interval.
        const auto request = to_bytes({0x80, 1, 8, 1, 16, 0xe8, 7});
        ASSERT_TRUE(sink.on_message({{aa::protocol::ChannelRole::sensors, 1, {}}, request}));
        const auto now = aa::core::Location::now_ms();
        ASSERT_TRUE(sink.poll_location(aa::core::Location{now - 1, 1, 2, 3}, now));
        ASSERT_TRUE(worker.update({now, 4, 5, 6}));
        ASSERT_TRUE(sink.poll_location(worker.current(), now));
        ASSERT_EQ(sent, 2U);  // subscription reply and first fix

        // Hold the handoff reader back until the clear is queued. The
        // supervisor cannot yet promise that the second fix is gone.
        auto call = std::async(std::launch::async, [&] {
            return withdraw ? service.set_location_provider(sender, false) : service.push_location(sender, {});
        });
        pollfd queued{pair[1], POLLIN, 0};
        ASSERT_EQ(::poll(&queued, 1, 1000), 1);
        EXPECT_EQ(call.wait_for(10ms), std::future_status::timeout);
        // Even after dequeue, an in-progress session send must finish first.
        std::future<bool> processed;
        worker.with_current([&](const auto& pending) {
            EXPECT_TRUE(pending);
            processed = std::async(std::launch::async, [&] {
                const auto event = aa::tools::receive_video_handoff(pair[1], aa::core::Milliseconds{500}, &worker);
                return event && event.value().kind == aa::tools::VideoHandoffKind::location_clear;
            });
            EXPECT_EQ(call.wait_for(10ms), std::future_status::timeout);
        });
        ASSERT_TRUE(processed.get());
        ASSERT_TRUE(call.get());
        EXPECT_EQ(worker.declared(), !withdraw);
        ASSERT_TRUE(worker.with_current([&](const auto& fix) { return sink.poll_location(fix, now + 1000); }));
        EXPECT_EQ(sent, 2U);
        ::close(pair[0]);
        ::close(pair[1]);
    }
}

TEST(ManagedWiredWorker, OrphanKeepsScreenAndAudioUnprovenAfterSupervisorIsKilled) {
    Scratch scratch;
    ASSERT_FALSE(scratch.path.empty());
    const auto script = scratch.path / "worker";
    // Report successful exec over the inherited input descriptor. Stay
    // alive despite handoff EOF, like a worker blocked in a device call.
    std::ofstream{script} << "#!/bin/sh\necho ready >&4\nexec sleep 10\n";
    ASSERT_EQ(::chmod(script.c_str(), 0700), 0);
    int ready[2];
    ASSERT_EQ(::pipe2(ready, O_CLOEXEC), 0);
    // Reap the orphan here instead of leaving it to the host's init.
    int previous{};
    ASSERT_EQ(::prctl(PR_GET_CHILD_SUBREAPER, &previous), 0);
    ASSERT_EQ(::prctl(PR_SET_CHILD_SUBREAPER, 1), 0);
    const auto supervisor = ::fork();
    if (supervisor == 0) {
        if (::setpgid(0, 0) != 0) ::_exit(1);
        aa::ipc::ResourceGrantCore grants{41};
        wr::ManagedVideoBroker video;
        wr::ScreenBaseline baseline;
        wr::WiredWorker worker;
        if (!baseline.poll(grants, video, false) ||
            !worker.start(script, {{17}, "1-2.3"}, scratch.path / "store", ready[1],
                          aa::config::default_video_profiles(), {}, false, {}, baseline.descriptor())) ::_exit(2);
        for (;;) ::pause();
    }
    ASSERT_GT(supervisor, 0);
    ::close(ready[1]);
    pollfd event{ready[0], POLLIN, 0};
    EXPECT_EQ(::poll(&event, 1, 2000), 1);
    EXPECT_NE(event.revents & POLLIN, 0);
    ::close(ready[0]);
    EXPECT_EQ(::kill(supervisor, SIGKILL), 0);
    EXPECT_EQ(::waitpid(supervisor, nullptr, 0), supervisor);

    aa::ipc::ResourceGrantCore fresh{42};
    wr::ManagedVideoBroker video;
    wr::ScreenBaseline baseline;
    constexpr auto screen = aa::ipc::ResourceKind::screen;
    EXPECT_FALSE(baseline.poll(fresh, video, false));
    EXPECT_EQ(fresh.state_of(screen), aa::ipc::ResourceState::unproven);
    EXPECT_FALSE(wr::AudioBaseline::poll(fresh, baseline.descriptor(), false));
    EXPECT_EQ(fresh.state_of(aa::ipc::ResourceKind::audio), aa::ipc::ResourceState::unproven);
    EXPECT_EQ(::kill(-supervisor, SIGKILL), 0);
    EXPECT_GT(::waitpid(-supervisor, nullptr, 0), 0);
    EXPECT_EQ(::prctl(PR_SET_CHILD_SUBREAPER, previous), 0);
    EXPECT_FALSE(baseline.poll(fresh, video, true));
    EXPECT_TRUE(baseline.poll(fresh, video, false));
    EXPECT_EQ(fresh.state_of(screen), aa::ipc::ResourceState::idle);
    // The same lease proves audio, once this process uses none itself.
    EXPECT_FALSE(wr::AudioBaseline::poll(fresh, baseline.descriptor(), true));
    EXPECT_EQ(fresh.state_of(aa::ipc::ResourceKind::audio), aa::ipc::ResourceState::unproven);
    EXPECT_TRUE(wr::AudioBaseline::poll(fresh, baseline.descriptor(), false));
    EXPECT_EQ(fresh.state_of(aa::ipc::ResourceKind::audio), aa::ipc::ResourceState::idle);
    EXPECT_TRUE(wr::AudioBaseline::poll(fresh, -1, true)); // proven stays proven
}

TEST(ManagedWiredWorker, UnacknowledgedWithdrawalReapsTheWorker) {
    Scratch scratch;
    ASSERT_FALSE(scratch.path.empty());
    auto input = aa::ipc::InputServer::listen({(scratch.path / "input.sock").string()}, {aa::ipc::current_uid()});
    ASSERT_TRUE(input);
    const auto script = scratch.path / "stalled-worker";
    std::ofstream{script} << "#!/bin/sh\nexec sleep 30\n";
    ASSERT_EQ(::chmod(script.c_str(), 0700), 0);
    wr::WiredWorker worker;
    ASSERT_TRUE(worker.start(script, {{17}, "1-2.3"}, scratch.path / "store", input.value().native_handle()));
    worker.clear_location(true);
    EXPECT_FALSE(worker.running());
}

TEST(ManagedWiredWorker, NavigationFocusHandoffValidatesHolder) {
    int handoff[2]{-1, -1};
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, handoff), 0);
    for (const bool phone : {false, true}) {
        ASSERT_TRUE(aa::tools::send_navigation_focus(handoff[0], phone));
        const auto event = aa::tools::receive_video_handoff(handoff[1], aa::core::Milliseconds{1000});
        ASSERT_TRUE(event);
        EXPECT_EQ(event.value().kind, aa::tools::VideoHandoffKind::navigation_focus);
        EXPECT_EQ(event.value().phone_navigation_focus, phone);
    }
    const auto kind = static_cast<std::uint32_t>(aa::tools::VideoHandoffKind::navigation_focus);
    const aa::tools::VideoHandoffPacket packet{kind, 2, 0, 0};
    ASSERT_TRUE(aa::tools::send_video_handoff_bytes(handoff[0], &packet, sizeof(packet)));
    EXPECT_FALSE(aa::tools::receive_video_handoff(handoff[1], aa::core::Milliseconds{1000}));
    ::close(handoff[0]);
    ::close(handoff[1]);
}

TEST(ManagedWiredWorker, NightModeHandoffCarriesOnlyTheDayNightValue) {
    // Live day/night (#221): supervisor -> worker packets, no descriptors.
    int handoff[2]{-1, -1};
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, handoff), 0);
    for (const bool night : {true, false}) {
        ASSERT_TRUE(aa::tools::send_video_handoff_night_mode(handoff[0], night));
        const auto event = aa::tools::receive_video_handoff(handoff[1], aa::core::Milliseconds{1000});
        ASSERT_TRUE(event);
        EXPECT_EQ(event.value().kind, aa::tools::VideoHandoffKind::night_mode);
        EXPECT_FALSE(event.value().producer.has_value());
        EXPECT_EQ(event.value().night, night);
    }
    // A value other than 0|1 or stray fields are refused.
    const auto kind = static_cast<std::uint32_t>(aa::tools::VideoHandoffKind::night_mode);
    for (const auto packet : {aa::tools::VideoHandoffPacket{kind, 2, 0, 0},
                              aa::tools::VideoHandoffPacket{kind, 1, 7, 0},
                              aa::tools::VideoHandoffPacket{kind, 1, 0, 7}}) {
        ASSERT_EQ(::send(handoff[0], &packet, sizeof(packet), 0), static_cast<ssize_t>(sizeof(packet)));
        const auto event = aa::tools::receive_video_handoff(handoff[1], aa::core::Milliseconds{1000});
        ASSERT_FALSE(event);
        EXPECT_EQ(event.error().code(), aa::ErrorCode::transport_io);
    }
    aa::tools::VideoHandoffPacket packet{kind, 1, 0, 0};
    iovec payload{&packet, sizeof(packet)};
    alignas(cmsghdr) std::array<char, CMSG_SPACE(sizeof(int))> control{};
    msghdr message{};
    message.msg_iov = &payload;
    message.msg_iovlen = 1;
    message.msg_control = control.data();
    message.msg_controllen = control.size();
    auto* rights = CMSG_FIRSTHDR(&message);
    ASSERT_NE(rights, nullptr);
    rights->cmsg_level = SOL_SOCKET;
    rights->cmsg_type = SCM_RIGHTS;
    rights->cmsg_len = CMSG_LEN(sizeof(int));
    std::memcpy(CMSG_DATA(rights), &handoff[0], sizeof(int));
    ASSERT_EQ(::sendmsg(handoff[0], &message, MSG_NOSIGNAL), static_cast<ssize_t>(sizeof(packet)));
    const auto event = aa::tools::receive_video_handoff(handoff[1], aa::core::Milliseconds{1000});
    ::close(handoff[0]);
    ::close(handoff[1]);
    ASSERT_FALSE(event);
    EXPECT_EQ(event.error().code(), aa::ErrorCode::transport_io);
}

TEST(ManagedWiredWorker, ScreenHandoffPreservesHideAndShowGenerations) {
    int handoff[2]{-1, -1};
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, handoff), 0);
    for (auto generation : {1ULL, 2ULL, 0x100000001ULL}) {
        ASSERT_TRUE(aa::tools::send_video_handoff_screen(handoff[0], generation));
        const auto event = aa::tools::receive_video_handoff(handoff[1], aa::core::Milliseconds{1000});
        ASSERT_TRUE(event);
        EXPECT_EQ(event.value().kind, aa::tools::VideoHandoffKind::screen);
        EXPECT_EQ(event.value().screen_generation, generation);
        EXPECT_FALSE(event.value().producer);
    }
    ::close(handoff[0]);
    ::close(handoff[1]);
}

TEST(ManagedWiredWorker, IdrRecoveryHandoffCarriesOnlyTheStrategy) {
    // Live wired.idr_recovery (#221, 1.11.0): supervisor -> worker packets.
    int handoff[2]{-1, -1};
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, handoff), 0);
    for (const auto strategy : {aa::ipc::IdrRecoveryStrategy::transition, aa::ipc::IdrRecoveryStrategy::nudge,
                                aa::ipc::IdrRecoveryStrategy::auto_escalate}) {
        ASSERT_TRUE(aa::tools::send_video_handoff_idr_recovery(handoff[0], strategy));
        const auto event = aa::tools::receive_video_handoff(handoff[1], aa::core::Milliseconds{1000});
        ASSERT_TRUE(event);
        EXPECT_EQ(event.value().kind, aa::tools::VideoHandoffKind::idr_recovery);
        EXPECT_FALSE(event.value().producer.has_value());
        EXPECT_EQ(event.value().idr_recovery, strategy);
    }
    // A strategy outside 0..2 or stray fields are refused.
    for (const auto packet : {aa::tools::VideoHandoffPacket{6, 3, 0, 0}, aa::tools::VideoHandoffPacket{6, 1, 0, 9}}) {
        ASSERT_EQ(::send(handoff[0], &packet, sizeof(packet), 0), static_cast<ssize_t>(sizeof(packet)));
        const auto event = aa::tools::receive_video_handoff(handoff[1], aa::core::Milliseconds{1000});
        ASSERT_FALSE(event);
        EXPECT_EQ(event.error().code(), aa::ErrorCode::transport_io);
    }
    ::close(handoff[0]);
    ::close(handoff[1]);
}

TEST(ManagedWiredWorker, EveryAcceptedRuntimeValueParsesWithTheWorkersParsers) {
    // Review of #364: "-0" passed the settings validator but made the worker
    // exit 2. Every value RuntimeSettings accepts for a wired setting must
    // parse with the worker's own flag parser.
    std::vector<std::string> candidates{"match", "-0", "00", "04", "+4", " 4", "4 ", "0x4", "181", "on", "off",
                                        "auto", "nudge", "transition", "ON", "", "1e2"};
    for (int number = 0; number <= 200; ++number) candidates.push_back(std::to_string(number));
    std::size_t accepted = 0;
    for (const auto& value : candidates) {
        aa::ipc::RuntimeSettings settings{{}};
        if (settings.set("wired.video_delay_ms", value)) {
            ++accepted;
            std::optional<std::int64_t> parsed;
            EXPECT_TRUE(aa::tools::parse_video_delay_ms(value, parsed)) << value;
        }
        if (settings.set("wired.video_pacing", value)) {
            ++accepted;
            bool pacing{};
            EXPECT_TRUE(aa::tools::parse_video_pacing(value, pacing)) << value;
        }
        if (settings.set("wired.idr_recovery", value)) {
            ++accepted;
            aa::ipc::IdrRecoveryStrategy strategy{};
            EXPECT_TRUE(aa::ipc::parse_idr_recovery_strategy(value, strategy)) << value;
        }
    }
    EXPECT_EQ(accepted, 182U + 2U + 3U);  // match and 0..180, on|off, three strategies
    for (const auto* refused : {"-0", "00", "04", "+4"}) {
        aa::ipc::RuntimeSettings settings{{}};
        EXPECT_FALSE(settings.set("wired.video_delay_ms", refused)) << refused;
    }
}

TEST(ManagedWiredWorker, LaunchCarriesTheWiredRuntimeSettings) {
    Scratch scratch;
    ASSERT_FALSE(scratch.path.empty());
    auto input = aa::ipc::InputServer::listen({(scratch.path / "input.sock").string()}, {aa::ipc::current_uid()});
    ASSERT_TRUE(input);
    const auto worker_script = scratch.path / "fake-receiver";
    {
        std::ofstream fixture{worker_script};
        fixture << "#!/bin/bash\nprintf '%s\\n' \"$@\" > \"${0%/*}/args\"\n";
    }
    ASSERT_EQ(::chmod(worker_script.c_str(), 0700), 0);
    wr::WiredWorker worker;
    ASSERT_TRUE(worker.start(worker_script, {{17}, "1-2.3"}, scratch.path / "store", input.value().native_handle(),
                             aa::config::default_video_profiles(), {}, false,
                             {"--idr-recovery", "transition", "--video-pacing", "on", "--video-delay-ms", "40"}));
    ASSERT_TRUE(worker.wait_exit());
    std::ifstream args{scratch.path / "args"};
    const std::string text{std::istreambuf_iterator<char>{args}, std::istreambuf_iterator<char>{}};
    EXPECT_NE(text.find("--idr-recovery\ntransition\n--video-pacing\non\n--video-delay-ms\n40\n"),
              std::string::npos)
        << text;
    // #245: a short link-loss window, so wireless can take over soon after an unplug.
    EXPECT_NE(text.find("--reconnect-ms\n5000\n"), std::string::npos) << text;
}

// #431: the supervisor's saved driving_limits reaches the wired worker's command line.
TEST(ManagedWiredWorker, LaunchCarriesTheSavedDrivingLimits) {
    Scratch scratch;
    ASSERT_FALSE(scratch.path.empty());
    auto input = aa::ipc::InputServer::listen({(scratch.path / "input.sock").string()}, {aa::ipc::current_uid()});
    ASSERT_TRUE(input);
    const auto worker_script = scratch.path / "fake-receiver";
    {
        std::ofstream fixture{worker_script};
        fixture << "#!/bin/bash\nprintf '%s\\n' \"$@\" > \"${0%/*}/args\"\n";
    }
    ASSERT_EQ(::chmod(worker_script.c_str(), 0700), 0);
    for (const bool limits : {true, false}) {
        aa::ipc::RuntimeSettings settings{{}};
        ASSERT_TRUE(settings.set("driving_limits", limits ? "on" : "off"));
        wr::WiredWorker worker;
        ASSERT_TRUE(worker.start(worker_script, {{17}, "1-2.3"}, scratch.path / "store",
                                 input.value().native_handle(), aa::config::default_video_profiles(), {}, false,
                                 settings.wired_worker_arguments()));
        ASSERT_TRUE(worker.wait_exit());
        std::ifstream args{scratch.path / "args"};
        const std::string text{std::istreambuf_iterator<char>{args}, std::istreambuf_iterator<char>{}};
        EXPECT_EQ(text.find("--driving-limits\non\n") != std::string::npos, limits) << text;
    }
}

// #186: over USB the worker offers exactly what `automatic` planned.
TEST(ManagedWiredWorker, LaunchCarriesTheAutomaticOffer) {
    Scratch scratch;
    ASSERT_FALSE(scratch.path.empty());
    auto input = aa::ipc::InputServer::listen({(scratch.path / "input.sock").string()}, {aa::ipc::current_uid()});
    ASSERT_TRUE(input);
    const auto worker_script = scratch.path / "fake-receiver";
    {
        std::ofstream fixture{worker_script};
        fixture << "#!/bin/bash\nprintf '%s\\n' \"$@\" > \"${0%/*}/args\"\n";
    }
    ASSERT_EQ(::chmod(worker_script.c_str(), 0700), 0);
    const std::string baseline = "1280x720@30:h264,800x480@30:h264\n--exact-video-profiles\n";
    using Case = std::array<std::string, 3>;  // saved path, reported path, cause
    for (const auto& [saved, reported, cause] : {Case{"automatic", "gpu_zero_copy", ""},
                                                 Case{"automatic", "gpu_zero_copy", "runtime_missing"},
                                                 Case{"nvdec_cpu", "nvdec_cpu", ""}}) {
        aa::ipc::VideoSettings video{scratch.path / "video-settings", aa::config::default_video_profiles(), false};
        ASSERT_TRUE(video.set_path(saved));
        ASSERT_TRUE(video.report_support(reported, cause));
        video.begin_projection();
        wr::WiredWorker worker;
        ASSERT_TRUE(worker.start(worker_script, {{17}, "1-2.3"}, scratch.path / "store",
                                 input.value().native_handle(),
                                 video.begin_phone(aa::ipc::Viewport{1920, 1080, 160})));
        ASSERT_TRUE(worker.wait_exit());
        std::ifstream args{scratch.path / "args"};
        const std::string text{std::istreambuf_iterator<char>{args}, std::istreambuf_iterator<char>{}};
        EXPECT_NE(text.find("--video-profiles\n" + (cause.empty() ? "1920x1080@60:h264," + baseline : baseline)),
                  std::string::npos) << text;
    }
}

TEST(ManagedWiredWorker, LaunchCarriesTheStoredNightMode) {
    Scratch scratch;
    ASSERT_FALSE(scratch.path.empty());
    auto input = aa::ipc::InputServer::listen({(scratch.path / "input.sock").string()}, {aa::ipc::current_uid()});
    ASSERT_TRUE(input);
    const auto worker_script = scratch.path / "fake-receiver";
    {
        std::ofstream fixture{worker_script};
        fixture << "#!/bin/bash\nprintf '%s\\n' \"$@\" > \"${0%/*}/args\"\n";
    }
    ASSERT_EQ(::chmod(worker_script.c_str(), 0700), 0);
    for (const bool night : {true, false}) {
        wr::WiredWorker worker;
        ASSERT_TRUE(worker.start(worker_script, {{17}, "1-2.3"}, scratch.path / "store",
                                 input.value().native_handle(), aa::config::default_video_profiles(), {}, night));
        ASSERT_TRUE(worker.wait_exit());
        std::ifstream args{scratch.path / "args"};
        const std::string text{std::istreambuf_iterator<char>{args}, std::istreambuf_iterator<char>{}};
        if (night) {
            EXPECT_NE(text.find("--night-mode\nnight\n"), std::string::npos) << text;
        } else {
            EXPECT_EQ(text.find("--night-mode"), std::string::npos) << text;
        }
    }
}

TEST(ManagedWiredWorker, FindsApprovedSerialOnAnotherPortAndRemembersAccessoryLocation) {
    Scratch scratch;
    ASSERT_FALSE(scratch.path.empty());
    const auto device = scratch.path / "1-2.3";
    ASSERT_TRUE(std::filesystem::create_directory(device));
    const auto attribute = [&](const char* name, const char* value) {
        std::ofstream{device / name} << value << '\n';
    };
    attribute("idVendor", "18d1");
    attribute("idProduct", "4000");
    attribute("serial", "approved-native-serial");
    const aa::trust::WiredIdentity identity{
        "18d1", "4000", "approved-native-serial", "Android", "Android Auto",
        "approved-accessory-serial", "1-1"};
    const std::vector<aa::trust::ApprovedPhone> approved{
        {{17}, identity, aa::trust::IdentityStrength::serial_backed}};

    const auto found = wr::find_wired_candidate(approved, {}, scratch.path);
    ASSERT_TRUE(found);
    EXPECT_EQ(found->port, "1-2.3");
    EXPECT_EQ(found->phone.value, 17U);
    EXPECT_FALSE(wr::find_wired_candidate({}, {}, scratch.path));

    attribute("idProduct", "2d01");
    attribute("manufacturer", "Android");
    attribute("product", "Android Auto");
    attribute("serial", "approved-accessory-serial");
    // A unique accessory identity is found on any port, such as after a
    // supervisor restart left the phone in accessory mode (#240 review P3-6).
    EXPECT_TRUE(wr::find_wired_candidate(approved, {}, scratch.path));
    EXPECT_TRUE(wr::find_wired_candidate(approved, found, scratch.path));

    // Two approved phones that share the accessory identity: only the
    // enrolment port or the last-used port identifies the phone.
    auto twin = identity;
    twin.usb_serial = "other-native-serial";
    const std::vector<aa::trust::ApprovedPhone> twins{
        {{17}, identity, aa::trust::IdentityStrength::serial_backed},
        {{18}, twin, aa::trust::IdentityStrength::serial_backed}};
    EXPECT_FALSE(wr::find_wired_candidate(twins, {}, scratch.path));
    const auto remembered = wr::find_wired_candidate(twins, found, scratch.path);
    ASSERT_TRUE(remembered);
    EXPECT_EQ(remembered->phone.value, 17U);
    EXPECT_EQ(wr::find_wired_candidates(twins, found, scratch.path).size(), 1U);
}

TEST(ManagedWiredWorker, StopReapsWorkerAndKeepsTheTwoSupervisorListeners) {
    Scratch scratch;
    ASSERT_FALSE(scratch.path.empty());
    const auto video_path = scratch.path / "video.sock";
    const auto input_path = scratch.path / "input.sock";
    auto video = aa::ipc::VideoServer::listen({video_path.string()}, {{}, aa::ipc::current_uid()});
    auto input = aa::ipc::InputServer::listen({input_path.string()}, {aa::ipc::current_uid()});
    ASSERT_TRUE(video);
    ASSERT_TRUE(input);

    const auto worker_script = scratch.path / "fake-receiver";
    const auto ready_fifo = scratch.path / "ready";
    ASSERT_EQ(::mkfifo(ready_fifo.c_str(), 0600), 0);
    // Open reader side nonblocking before spawn so writer never deadlocks on startup.
    const int ready_rd = ::open(ready_fifo.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    ASSERT_GE(ready_rd, 0);
    {
        // Use a backgrounded sleep + `wait` (POSIX-interruptible by trapped
        // SIGTERM, unlike `read -t` which defers traps in bash 5.2) and a
        // builtin redirect in the trap so SIGTERM writes the marker without
        // spawning an external binary under CI load.
        std::ofstream fixture{worker_script};
        fixture << "#!/bin/bash\n"
                   "set -eu\n"
                   "[[ -S /proc/self/fd/3 && -S /proc/self/fd/4 ]]\n"
                   "dir=${0%/*}\n"
                   "sleeper=''\n"
                   "trap 'printf stopped > \"$dir/stopped\"; "
                   "[[ -n \"$sleeper\" ]] && kill \"$sleeper\" 2>/dev/null || true; exit 0' TERM\n"
                   "sleep 5 &\n"
                   "sleeper=$!\n"
                   "printf 'ready\\n' > \"$dir/ready\"\n"
                   "wait \"$sleeper\" || true\n";
        ASSERT_TRUE(fixture);
    }
    ASSERT_EQ(::chmod(worker_script.c_str(), 0700), 0);

    wr::WiredWorker worker;
    ASSERT_TRUE(worker.start(worker_script, {{17}, "1-2.3"}, scratch.path / "store",
                             input.value().native_handle()));
    // Synchronize on the ready FIFO via poll and drain the readiness line
    // before signalling SIGTERM.
    {
        std::array<char, 32> buf{};
        std::string ready_msg;
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (ready_msg.find("ready\n") == std::string::npos) {
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - std::chrono::steady_clock::now());
            ASSERT_GT(left.count(), 0) << "worker fixture never signalled ready";
            pollfd pfd{ready_rd, POLLIN, 0};
            int poll_rc;
            do {
                poll_rc = ::poll(&pfd, 1, static_cast<int>(left.count()));
            } while (poll_rc < 0 && errno == EINTR);
            ASSERT_GT(poll_rc, 0);
            const ssize_t n = ::read(ready_rd, buf.data(), buf.size());
            if (n > 0) {
                ready_msg.append(buf.data(), static_cast<std::size_t>(n));
            } else if (n == 0) {
                break;
            }
        }
        ASSERT_NE(ready_msg.find("ready\n"), std::string::npos);
    }
    ::close(ready_rd);

    const auto stop_started = std::chrono::steady_clock::now();
    const auto status = worker.stop();
    const auto stop_elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - stop_started);
    EXPECT_FALSE(worker.running());
    EXPECT_TRUE(std::filesystem::exists(scratch.path / "stopped"))
        << "worker did not run SIGTERM trap before reap (stop took " << stop_elapsed.count()
        << " ms)";
    EXPECT_LT(stop_elapsed.count(), 2000)
        << "worker.stop() exceeded bounded stop/reap window";
    ASSERT_TRUE(status.has_value());
    ASSERT_TRUE(WIFEXITED(*status)) << "worker wait status " << *status;
    EXPECT_EQ(WEXITSTATUS(*status), 0);
    auto inherited_video = aa::ipc::VideoServer::adopt_listener(
        ::dup(video.value().native_handle()), {{}, aa::ipc::current_uid()});
    auto inherited_input = aa::ipc::InputServer::adopt_listener(
        ::dup(input.value().native_handle()), {aa::ipc::current_uid()});
    ASSERT_TRUE(inherited_video);
    ASSERT_TRUE(inherited_input);
    inherited_video.value().close();
    inherited_input.value().close();
    EXPECT_TRUE(std::filesystem::is_socket(video_path));
    EXPECT_TRUE(std::filesystem::is_socket(input_path));
}

// #520: SIGKILL does not end a worker the kernel holds. stop() still returns,
// and nothing else may take its pid or its USB device until it is reaped.
TEST(ManagedWiredWorker, StopIsBoundedAndNoSecondWorkerStartsWhileAKilledOneIsSlowToExit) {
    Scratch scratch;
    ASSERT_FALSE(scratch.path.empty());
    auto input = aa::ipc::InputServer::listen({(scratch.path / "input.sock").string()}, {aa::ipc::current_uid()});
    ASSERT_TRUE(input);
    const auto script = scratch.path / "stuck-worker";
    std::ofstream{script} << "#!/bin/sh\ntrap '' TERM\nexec sleep 30\n";
    ASSERT_EQ(::chmod(script.c_str(), 0700), 0);
    const wr::WiredCandidate phone{{17}, "1-2.3"};
    wr::WiredWorker worker;
    const auto start = [&] {
        return worker.start(script, phone, scratch.path / "store", input.value().native_handle());
    };
    ASSERT_TRUE(start());

    HeldReaping held;
    const auto stop_started = std::chrono::steady_clock::now();
    EXPECT_FALSE(worker.stop().has_value());
    EXPECT_LT(std::chrono::steady_clock::now() - stop_started, 2s);
    EXPECT_FALSE(worker.running());
    EXPECT_TRUE(worker.exiting());
    ASSERT_TRUE(worker.held());
    EXPECT_EQ(worker.held()->port, phone.port);
    EXPECT_FALSE(start());
    EXPECT_FALSE(worker.start_probe(script, "1-2.3", scratch.path / "store"));
    EXPECT_FALSE(worker.poll_probe());
    // A loop that keeps calling stop() is not slowed down either.
    const auto again = std::chrono::steady_clock::now();
    for (int i = 0; i < 20; ++i) EXPECT_FALSE(worker.stop().has_value());
    EXPECT_LT(std::chrono::steady_clock::now() - again, 500ms);

    held.release();
    const auto until = std::chrono::steady_clock::now() + 5s;
    while (worker.exiting() && std::chrono::steady_clock::now() < until) std::this_thread::sleep_for(5ms);
    EXPECT_FALSE(worker.exiting());
    EXPECT_FALSE(worker.held());
    EXPECT_TRUE(start());
    EXPECT_TRUE(worker.running());
}

// #520: the kernel answers a string descriptor under the device lock, which a
// worker's USB reset holds. The scan must not read a port a worker holds.
TEST(ManagedWiredWorker, ScansDoNotReadThePortAWorkerHolds) {
    Scratch scratch;
    ASSERT_FALSE(scratch.path.empty());
    const auto device = scratch.path / "1-2";
    ASSERT_TRUE(std::filesystem::create_directory(device));
    // Opening a FIFO nobody writes blocks, as the kernel would.
    ASSERT_EQ(::mkfifo((device / "serial").c_str(), 0600), 0);
    const std::vector<aa::trust::ApprovedPhone> phones{
        {{17}, aa::trust::WiredIdentity{"18d1", "4ee1", "s", "m", "n", "a", "1-2"},
         aa::trust::IdentityStrength::serial_backed}};
    const auto worker = wr::find_wired_candidates(phones, {}, scratch.path, {{{17}, "1-2"}});
    ASSERT_EQ(worker.size(), 1U);
    EXPECT_EQ(worker[0].phone.value, 17U);
    EXPECT_TRUE(wr::find_wired_candidates(phones, {}, scratch.path, {{{}, "1-2"}}).empty());
    EXPECT_TRUE(wr::find_wired_candidates({}, {}, scratch.path, {{{17}, "1-2"}}).empty());
    EXPECT_TRUE(wr::find_unknown_wired(phones, scratch.path, {{{}, "1-2"}}).empty());
    // Unplugged: no longer attached, whoever held it.
    std::filesystem::remove_all(device);
    EXPECT_TRUE(wr::find_wired_candidates(phones, {}, scratch.path, {{{17}, "1-2"}}).empty());
}

TEST(ManagedWiredWorker, LateClientConnectSurvivesFailedFirstWorkerAndReceivesFrameFromSecond) {
    Scratch scratch;
    ASSERT_FALSE(scratch.path.empty());
    const auto video_path = scratch.path / "video.sock";
    const auto input_path = scratch.path / "input.sock";
    auto video = aa::ipc::VideoServer::listen({video_path.string()}, {{}, aa::ipc::current_uid()});
    auto input = aa::ipc::InputServer::listen({input_path.string()}, {aa::ipc::current_uid()});
    ASSERT_TRUE(video);
    ASSERT_TRUE(input);
    wr::ManagedVideoBroker broker;

    // Worker 1 starts BEFORE the display connects (P1-1), synchronized via FIFO.
    const auto worker1_script = scratch.path / "worker1-fail";
    const auto started_fifo = scratch.path / "w1-started";
    const auto gate_fifo = scratch.path / "w1-gate";
    ASSERT_EQ(::mkfifo(started_fifo.c_str(), 0600), 0);
    ASSERT_EQ(::mkfifo(gate_fifo.c_str(), 0600), 0);
    const int started_rd = ::open(started_fifo.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    ASSERT_GE(started_rd, 0);
    // Hold gate write end open until after client connects and handoff is sent.
    const int gate_rd_keep = ::open(gate_fifo.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    const int gate_wr = ::open(gate_fifo.c_str(), O_WRONLY | O_CLOEXEC);
    ASSERT_GE(gate_rd_keep, 0);
    ASSERT_GE(gate_wr, 0);
    {
        std::ofstream fixture{worker1_script};
        fixture << "#!/bin/bash\n"
                   "set -eu\n"
                   "[[ -S /proc/self/fd/3 && -S /proc/self/fd/4 ]]\n"
                   "dir=${0%/*}\n"
                   "printf 'up\\n' > \"$dir/w1-started\"\n"
                   "read -r -t 5 < \"$dir/w1-gate\"\n"
                   "exit 3\n";
        ASSERT_TRUE(fixture);
    }
    ASSERT_EQ(::chmod(worker1_script.c_str(), 0700), 0);

    wr::WiredWorker worker1;
    ASSERT_TRUE(worker1.start(worker1_script, {{17}, "1-2.3"}, scratch.path / "store",
                              input.value().native_handle()));
    {
        pollfd pfd{started_rd, POLLIN, 0};
        int rc;
        do { rc = ::poll(&pfd, 1, 5000); } while (rc < 0 && errno == EINTR);
        ASSERT_GT(rc, 0);
    }
    ::close(started_rd);

    // Display connects AFTER worker 1 is already running. The supervisor (not
    // the worker) accepts the consumer and hands it off over fd 3.
    auto consumer = connect_broker_consumer({video_path.string()}, video.value(), broker);
    ASSERT_TRUE(consumer);
    ASSERT_TRUE(worker1.send_video_client(broker.client_fd(), broker.state_fd(), broker.limits()));

    // Release worker 1 so it fails (exit 3) and reap synchronously via waitpid.
    ASSERT_EQ(::write(gate_wr, "go\n", 3), 3);
    ::close(gate_wr);
    ::close(gate_rd_keep);
    ASSERT_TRUE(worker1.wait_exit());
    EXPECT_FALSE(worker1.running());

    // The supervisor's connection to the display survived worker 1's failure.
    EXPECT_FALSE(broker.poll(video.value()));
    EXPECT_TRUE(broker.has_connection());
    const auto still_open = consumer.value().receive(aa::core::Milliseconds{0});
    ASSERT_FALSE(still_open);
    EXPECT_EQ(still_open.error().code(), aa::ErrorCode::timeout);

    // Worker 2 (separate child process) receives the SAME connection via
    // SCM_RIGHTS handoff and delivers a real H.264 IDR access unit.
    int handoff[2]{-1, -1};
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, handoff), 0);
    ASSERT_TRUE(aa::tools::send_video_handoff_install(
        handoff[0], broker.client_fd(), broker.state_fd(), broker.limits()));

    const pid_t child = ::fork();
    ASSERT_GE(child, 0);
    if (child == 0) {
        ::close(handoff[0]);
        auto event = aa::tools::receive_video_handoff(handoff[1], aa::core::Milliseconds{2000});
        if (!event.has_value() || event.value().kind != aa::tools::VideoHandoffKind::install ||
            !event.value().producer.has_value()) {
            ::_exit(10);
        }
        wired_rx::VideoOutlet outlet{[](const std::string&) {}};
        outlet.install(std::move(*event.value().producer));
        const auto idr = to_bytes({0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x99});
        aa::protocol::MessageHeader hdr{};
        hdr.timestamp = aa::core::Nanoseconds{1'000'000};
        if (!outlet.on_message({hdr, idr}).has_value()) ::_exit(11);
        outlet.close();
        ::close(handoff[1]);
        ::_exit(0);
    }
    ::close(handoff[1]);
    int status = 0;
    while (::waitpid(child, &status, 0) < 0 && errno == EINTR) {}
    ::close(handoff[0]);
    ASSERT_TRUE(WIFEXITED(status) && WEXITSTATUS(status) == 0);

    // The original VideoConsumer receives worker 2's IDR cleanly.
    const auto rx = receive_complete(consumer.value());
    ASSERT_TRUE(rx);
    EXPECT_EQ(consumer.value().access_unit().frame, 1U);
    EXPECT_EQ(consumer.value().access_unit().payload,
              (std::vector<std::uint8_t>{0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x99}));
    EXPECT_EQ(consumer.value().rejected(), 0U);

    // Explicit release_connection closes with SHUT_WR -> consumer sees EOF.
    ASSERT_TRUE(broker.release_connection(&video.value()));
    const auto closed = consumer.value().receive(aa::core::Milliseconds{500});
    ASSERT_FALSE(closed);
    EXPECT_EQ(closed.error().code(), aa::ErrorCode::transport_closed);
}

TEST(ManagedWiredWorker, ShortStreamingWorkerHandsOffMonotonicIdsToReplacementChildProcess) {
    Scratch scratch;
    ASSERT_FALSE(scratch.path.empty());
    const auto video_path = scratch.path / "video.sock";
    auto video = aa::ipc::VideoServer::listen({video_path.string()}, {{}, aa::ipc::current_uid()});
    ASSERT_TRUE(video);
    wr::ManagedVideoBroker broker;

    auto consumer = connect_broker_consumer({video_path.string()}, video.value(), broker);
    ASSERT_TRUE(consumer);

    // Child process 1 sends a real IDR + delta through VideoOutlet and exits
    // abruptly (simulating a short wired run that exits within 30 s).
    const auto spawn_sender = [&](std::uint8_t tag, std::int64_t ts_ns, bool send_delta) {
        int handoff[2]{-1, -1};
        ASSERT_EQ(::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, handoff), 0);
        ASSERT_TRUE(aa::tools::send_video_handoff_install(
            handoff[0], broker.client_fd(), broker.state_fd(), broker.limits()));
        const pid_t child = ::fork();
        ASSERT_GE(child, 0);
        if (child == 0) {
            ::close(handoff[0]);
            auto event =
                aa::tools::receive_video_handoff(handoff[1], aa::core::Milliseconds{2000});
            if (!event.has_value() || !event.value().producer.has_value()) ::_exit(10);
            wired_rx::VideoOutlet outlet{[](const std::string&) {}};
            outlet.install(std::move(*event.value().producer));
            const auto idr = to_bytes({0x00, 0x00, 0x00, 0x01, 0x65, tag});
            aa::protocol::MessageHeader hdr{};
            hdr.timestamp = aa::core::Nanoseconds{ts_ns};
            if (!outlet.on_message({hdr, idr}).has_value()) ::_exit(11);
            if (send_delta) {
                const auto delta = to_bytes({0x00, 0x00, 0x00, 0x01, 0x41, tag});
                hdr.timestamp = aa::core::Nanoseconds{ts_ns + 33'000'000};
                if (!outlet.on_message({hdr, delta}).has_value()) ::_exit(12);
            }
            outlet.close();
            ::close(handoff[1]);
            ::_exit(0);
        }
        ::close(handoff[1]);
        int status = 0;
        while (::waitpid(child, &status, 0) < 0 && errno == EINTR) {}
        ::close(handoff[0]);
        ASSERT_TRUE(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    };

    spawn_sender(0x11, 1'000'000, /*send_delta=*/true);
    ASSERT_TRUE(receive_complete(consumer.value()));
    const auto frame1 = consumer.value().access_unit().frame;
    const auto seq1 = consumer.value().access_unit().sequence;
    EXPECT_EQ(consumer.value().access_unit().payload.back(), 0x11U);

    ASSERT_TRUE(receive_complete(consumer.value()));
    const auto frame2 = consumer.value().access_unit().frame;
    const auto seq2 = consumer.value().access_unit().sequence;
    EXPECT_GT(frame2, frame1);
    EXPECT_GT(seq2, seq1);

    // Replacement child process 2 adopts the SAME connection with a fresh
    // VideoOutlet and sends an IDR. Frame ID and sequence continue monotonically.
    spawn_sender(0x22, 200'000'000, /*send_delta=*/false);
    ASSERT_TRUE(receive_complete(consumer.value()));
    EXPECT_GT(consumer.value().access_unit().frame, frame2);
    EXPECT_GT(consumer.value().access_unit().sequence, seq2);
    EXPECT_EQ(consumer.value().access_unit().payload.back(), 0x22U);
    EXPECT_EQ(consumer.value().rejected(), 0U);
}

TEST(ManagedWiredWorker, ChildHandoffPreservesUnequalLimitsAndDeliversFragmentedIdr) {
    Scratch scratch;
    ASSERT_FALSE(scratch.path.empty());
    const auto video_path = scratch.path / "video.sock";
    auto video = aa::ipc::VideoServer::listen({video_path.string()}, {{}, aa::ipc::current_uid()});
    ASSERT_TRUE(video);
    wr::ManagedVideoBroker broker;

    // Negotiate explicitly unequal limits (4 KiB datagram, 128 KiB AU, 192 KiB
    // socket budget) and send a 32 KiB IDR (8+ fragments) through a real child
    // SCM_RIGHTS handoff to catch any datagram/AU field swap.
    aa::ipc::NegotiatedLimits custom{};
    custom.max_datagram_payload = 4096U;
    custom.max_access_unit_bytes = 128U * 1024U;
    custom.socket_budget_bytes = 192U * 1024U;
    auto consumer = connect_broker_consumer({video_path.string()}, video.value(), broker, custom);
    ASSERT_TRUE(consumer);
    ASSERT_EQ(broker.limits(), custom);

    constexpr std::size_t kIdrBytes = 32U * 1024U + 137U;
    const auto expected_idr = make_fragmented_idr(kIdrBytes, 0x3AU);

    int handoff[2]{-1, -1};
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, handoff), 0);
    ASSERT_TRUE(aa::tools::send_video_handoff_install(
        handoff[0], broker.client_fd(), broker.state_fd(), broker.limits()));

    const pid_t child = ::fork();
    ASSERT_GE(child, 0);
    if (child == 0) {
        ::close(handoff[0]);
        auto event = aa::tools::receive_video_handoff(handoff[1], aa::core::Milliseconds{2000});
        if (!event.has_value() || event.value().kind != aa::tools::VideoHandoffKind::install ||
            !event.value().producer.has_value()) {
            ::_exit(10);
        }
        if (event.value().producer->limits() != custom) {
            ::_exit(11);
        }
        wired_rx::VideoOutlet outlet{[](const std::string&) {}};
        outlet.install(std::move(*event.value().producer));
        aa::protocol::MessageHeader hdr{};
        hdr.timestamp = aa::core::Nanoseconds{1'000'000};
        if (!outlet.on_message({hdr, expected_idr}).has_value()) {
            ::_exit(12);
        }
        outlet.close();
        ::close(handoff[1]);
        ::_exit(0);
    }
    ::close(handoff[1]);
    int status = 0;
    while (::waitpid(child, &status, 0) < 0 && errno == EINTR) {}
    ::close(handoff[0]);
    ASSERT_TRUE(WIFEXITED(status) && WEXITSTATUS(status) == 0) << "child status=" << status;

    const auto rx = receive_complete(consumer.value());
    ASSERT_TRUE(rx);
    ASSERT_EQ(consumer.value().access_unit().payload.size(), expected_idr.size());
    for (std::size_t i = 0; i < expected_idr.size(); ++i) {
        ASSERT_EQ(consumer.value().access_unit().payload[i],
                  std::to_integer<std::uint8_t>(expected_idr[i]))
            << "mismatch at byte " << i;
    }
    EXPECT_EQ(consumer.value().rejected(), 0U);

    // Also verify default limits (16 KiB datagram, 4 MiB AU) deliver a 32 KiB+
    // fragmented IDR through handoff without swapping the two caps.
    auto default_consumer =
        connect_broker_consumer({video_path.string()}, video.value(), broker);
    ASSERT_TRUE(default_consumer);
    ASSERT_EQ(broker.limits(), aa::ipc::NegotiatedLimits{});
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, handoff), 0);
    ASSERT_TRUE(aa::tools::send_video_handoff_install(
        handoff[0], broker.client_fd(), broker.state_fd(), broker.limits()));
    const pid_t child2 = ::fork();
    ASSERT_GE(child2, 0);
    if (child2 == 0) {
        ::close(handoff[0]);
        auto event = aa::tools::receive_video_handoff(handoff[1], aa::core::Milliseconds{2000});
        if (!event.has_value() || !event.value().producer.has_value() ||
            event.value().producer->limits() != aa::ipc::NegotiatedLimits{}) {
            ::_exit(20);
        }
        wired_rx::VideoOutlet outlet{[](const std::string&) {}};
        outlet.install(std::move(*event.value().producer));
        aa::protocol::MessageHeader hdr{};
        hdr.timestamp = aa::core::Nanoseconds{2'000'000};
        if (!outlet.on_message({hdr, expected_idr}).has_value()) {
            ::_exit(21);
        }
        outlet.close();
        ::close(handoff[1]);
        ::_exit(0);
    }
    ::close(handoff[1]);
    status = 0;
    while (::waitpid(child2, &status, 0) < 0 && errno == EINTR) {}
    ::close(handoff[0]);
    ASSERT_TRUE(WIFEXITED(status) && WEXITSTATUS(status) == 0) << "child2 status=" << status;

    ASSERT_TRUE(receive_complete(default_consumer.value()));
    EXPECT_EQ(default_consumer.value().access_unit().payload.size(), expected_idr.size());
    EXPECT_EQ(default_consumer.value().rejected(), 0U);

    // Sender and receiver reject invalid/swapped limits.
    aa::ipc::NegotiatedLimits swapped{};
    swapped.max_datagram_payload = static_cast<std::uint32_t>(aa::ipc::kMaxAccessUnitBytes);
    swapped.max_access_unit_bytes = static_cast<std::uint32_t>(aa::ipc::kMaxDatagramPayload);
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, handoff), 0);
    EXPECT_FALSE(aa::tools::send_video_handoff_install(
        handoff[0], broker.client_fd(), broker.state_fd(), swapped));
    ::close(handoff[0]);
    ::close(handoff[1]);
}

} // namespace
