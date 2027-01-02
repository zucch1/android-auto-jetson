// SPDX-License-Identifier: GPL-3.0-or-later
// The sound relay between the managed wired worker and its supervisor
// (docs/audio-handoff.md §2.3, §6.2), with the real AudioControl behind it.
// The whole path runs in tests/managed_qa/wired_audio.py.
#include "../../tools/audio_relay.hpp"
#include "../../tools/wireless-receiver/WiredWorker.hpp"
#include "../dbus/Audiod.hpp"
#include "../wired_e2e/ScriptedAudio.hpp"

#include <gtest/gtest.h>

#include <fstream>
#include <iterator>
#include <sys/stat.h>

namespace {

using namespace aa::ipc;
using namespace std::chrono_literals;
using aa::tools::AudioRelay;
using aa::tools::AudioRelayClient;
using aa::tools::AudioRelaySocket;
using Clock = std::chrono::steady_clock;
using Map = std::map<std::string, std::string>;
constexpr aa::core::ConsumerId kOwner{1};
constexpr std::uint64_t kCore = 42;

struct Relay {
    AudioControl control;
    ResourceGrantCore core{kCore, &control, [this](const auto& event) { control.resource_changed(event); }};
    AudioRelay supervisor{control};
    AudioRelayClient worker;
    std::vector<std::pair<std::uint32_t, bool>> focus;
    bool phone_busy{};
    std::uint64_t link{}, deliveries{};

    Relay() {
        control.bind(core, [](const AudioEvent&) {});
        EXPECT_TRUE(core.report_baseline_clean(*core.pending_retire_fence(ResourceKind::audio)));
        EXPECT_TRUE(core.resume_grants(kCore, core.barrier_generation(), Clock::now()));
        worker.adopt(supervisor.open());
        begin();
    }
    void begin() {
        link = worker.begin_session(Clock::now(), {
            [this](auto state, auto unsolicited) {
                if (!phone_busy) focus.emplace_back(state, unsolicited);
                return !phone_busy;
            }});
    }
    bool say(std::uint32_t frames = 2048, audio::Byte role = 1, Clock::time_point at = Clock::now()) {
        const std::vector<audio::Byte> pcm(std::size_t{frames} * (role == 1 ? 4U : 2U), audio::Byte{7});
        return worker.deliver(link, role, 1'000'000 + ++deliveries * 42'667, pcm, at);
    }
    void turn() {
        for (int i = 0; i < 3; ++i) {
            supervisor.poll();
            control.poll(Clock::now());
            worker.poll(Clock::now());
        }
    }
    std::uint64_t grant() {
        const auto number = control.grant(kOwner, kCore, 0, 0, {{"capacity_ms", "10000"}, {"idle_hold_ms", "60"}},
                                          Clock::now());
        EXPECT_TRUE(number);
        return number ? number.value() : 0;
    }
    Map totals(std::uint64_t number) {
        Map out;
        control.describe_grant(number, out);
        return out;
    }
    std::string ungranted() {
        Map out;
        control.describe_resources(out);
        return out.at("audio.ungranted.media");
    }
};

TEST(AudioRelay, SoundCrossesOnce) {
    Relay r;
    const auto grant = r.grant();
    r.supervisor.poll();
    auto endpoint = r.control.open(kOwner, kCore, grant, r.control.session(), 3, 4096, Clock::now());
    ASSERT_TRUE(endpoint);
    test::Audiod audiod{endpoint.value(), kCore, grant, r.control.session()};
    ASSERT_TRUE(audiod.attach());
    for (int i = 0; i < 20; ++i) {
        // Latency and content time start when the worker got it, not here.
        ASSERT_TRUE(r.say(2048, 1, Clock::now() - 40ms));
        r.turn();
        audiod.read();
        audiod.present_all();
    }
    r.turn();
    EXPECT_EQ(audiod.heard[1].size(), 20U * 2048 * 4);
    EXPECT_EQ(r.totals(grant).at("media.submitted"), std::to_string(20 * 2048));
    EXPECT_GE(std::stoul(r.totals(grant).at("media.latency_max_ms")), 40U);
}

TEST(AudioRelay, AnAnswerForALinkThatIsOverIsDropped) {
    Relay r;
    const auto grant = r.grant();
    r.turn();
    ASSERT_TRUE(r.control.set_focus(kCore, grant, r.control.session(), 1)); // on its way
    r.worker.end_session(r.link, Clock::now());
    r.begin();
    r.turn();
    EXPECT_TRUE(r.focus.empty());
    ASSERT_TRUE(r.control.set_focus(kCore, grant, r.control.session(), 2));
    r.turn();
    EXPECT_EQ(r.focus, (std::vector<std::pair<std::uint32_t, bool>>{{2, true}}));
}

TEST(AudioRelay, ARevokeWaitsUntilTheWorkerSaysThatThePhoneWasTold) {
    Relay r;
    const auto grant = r.grant();
    r.turn();
    r.phone_busy = true;
    ASSERT_TRUE(r.core.revoke_resource(kOwner, kCore, "audio", grant, 5000, "other_app", Clock::now()));
    r.turn();
    EXPECT_EQ(r.core.state_of(ResourceKind::audio), ResourceState::revoking);
    r.phone_busy = false;
    r.turn();
    EXPECT_EQ(r.focus, (std::vector<std::pair<std::uint32_t, bool>>{{5, true}}));
    EXPECT_EQ(r.core.state_of(ResourceKind::audio), ResourceState::idle);
}

TEST(AudioRelay, OnlyTheNewestFocusAnswerReachesThePhone) {
    Relay r;
    const auto grant = r.grant();
    r.turn();
    r.phone_busy = true;
    for (const std::uint32_t state : {1U, 3U, 1U, 2U}) {
        ASSERT_TRUE(r.control.set_focus(kCore, grant, r.control.session(), state));
        r.turn();
    }
    r.phone_busy = false;
    r.turn();
    EXPECT_EQ(r.focus, (std::vector<std::pair<std::uint32_t, bool>>{{2, true}}));
    // The same answer again is a new one.
    ASSERT_TRUE(r.control.set_focus(kCore, grant, r.control.session(), 2));
    r.turn();
    EXPECT_EQ(r.focus.size(), 2U);
}

TEST(AudioRelay, AStuckSupervisorHoldsUpNobodyAndEndsTheSessionInTheEnd) {
    Relay r;
    const auto grant = r.grant();
    r.turn();
    std::uint64_t sent = 0;
    const auto begin = Clock::now();
    for (; sent < 500 && !r.worker.failure(); ++sent) {
        ASSERT_TRUE(r.say());
        r.worker.poll(Clock::now());
    }
    EXPECT_LT(Clock::now() - begin, 500ms);
    EXPECT_GE(sent, AudioRelayClient::kMaxWaiting + 10);
    EXPECT_LT(sent, 200U);
    EXPECT_EQ(r.worker.failure(), aa::ErrorCode::ipc_queue_full);
    EXPECT_FALSE(r.say());
    for (int i = 0; i < 20; ++i) r.turn();
    const auto t = r.totals(grant); // all but the one that found no room
    EXPECT_EQ(std::stoull(t.at("media.submitted")) + std::stoull(t.at("media.overflow")), (sent - 1) * 2048);
    EXPECT_EQ(r.ungranted(), "0");
}

TEST(AudioRelay, ASupervisorThatCaughtUpInTimeCostsNothing) {
    Relay r;
    const auto grant = r.grant();
    r.turn();
    // The worker's own queue is full, and the next message finds the socket empty.
    std::uint64_t sent = 0, room = 0;
    for (Relay probe; !probe.worker.failure(); ++room) (void)probe.say();
    for (; sent < room - 2; ++sent) ASSERT_TRUE(r.say());
    while (!r.worker.failure() && sent < room - 1) ASSERT_TRUE((++sent, r.say()));
    r.supervisor.poll(1000);
    for (int i = 0; i < 3; ++i, ++sent) ASSERT_TRUE(r.say());
    EXPECT_FALSE(r.worker.failure());
    for (int i = 0; i < 20; ++i) r.turn();
    EXPECT_EQ(r.totals(grant).at("media.submitted"), std::to_string(sent * 2048));
}

TEST(AudioRelay, WhatADeadWorkerHandedOverIsCountedBeforeItsSessionEnds) {
    Relay r;
    const auto grant = r.grant();
    r.turn();
    for (int i = 0; i < 3; ++i) ASSERT_TRUE(r.say());
    r.worker.adopt({}); // the kernel closes its end
    ASSERT_NE(r.control.session(), 0U);
    r.supervisor.finish();
    EXPECT_EQ(r.control.session(), 0U);
    EXPECT_LT(r.supervisor.descriptor(), 0);
    EXPECT_EQ(r.totals(grant).at("media.submitted"), std::to_string(3 * 2048));
    EXPECT_EQ(r.totals(grant).at("media.aa_cancel"), std::to_string(3 * 2048));
    EXPECT_EQ(r.core.state_of(ResourceKind::audio), ResourceState::granted);
}

TEST(AudioRelay, ADeliveryOverTheLimitEndsThePhoneSession) {
    Relay r;
    r.turn();
    EXPECT_FALSE(r.say(4801));
    EXPECT_FALSE(r.worker.failure());
    EXPECT_TRUE(r.say(3201, 2)); // the supervisor's rule
    r.turn();
    EXPECT_EQ(r.worker.failure(), aa::ErrorCode::protocol_malformed_message);
    EXPECT_EQ(r.control.session(), 0U);
    EXPECT_FALSE(r.say());
}

TEST(AudioRelay, TheSupervisorRefusesALinkOnce) {
    Relay r;
    r.worker.adopt({});
    const auto end = r.supervisor.open();
    const auto send = [&](aa::tools::AudioRelayHeader header, std::size_t pcm = 0) {
        std::vector<std::byte> bytes(sizeof header + pcm);
        std::memcpy(bytes.data(), &header, sizeof header);
        EXPECT_EQ(::send(end.get(), bytes.data(), bytes.size(), 0), static_cast<ssize_t>(bytes.size()));
    };
    using Header = aa::tools::AudioRelayHeader;
    send({.kind = Header::begin, .link = 1});
    for (int i = 0; i < 3; ++i) send({.kind = Header::deliver, .role = 2, .link = 1}, 3201 * 2);
    r.supervisor.poll();
    Header header;
    ASSERT_EQ(::recv(end.get(), &header, sizeof header, MSG_DONTWAIT), 48);
    EXPECT_EQ(header.kind, Header::refuse);
    EXPECT_LT(::recv(end.get(), &header, sizeof header, MSG_DONTWAIT), 0);
    EXPECT_GE(r.supervisor.descriptor(), 0);
}

TEST(AudioRelay, AtMostOneRefusalWaits) {
    using Header = aa::tools::AudioRelayHeader;
    Relay r;
    const auto end = r.supervisor.open();
    constexpr std::uint64_t kLinks = 3000;
    const std::vector<std::byte> bad(sizeof(Header) + 3); // half a frame
    for (std::uint64_t link = 1; link <= kLinks; ++link) {
        const Header begin{.kind = Header::begin, .link = link}, sound{.kind = Header::deliver, .role = 1, .link = link};
        auto bytes = bad;
        std::memcpy(bytes.data(), &sound, sizeof sound);
        ASSERT_EQ(::send(end.get(), &begin, sizeof begin, 0), 48);
        ASSERT_EQ(::send(end.get(), bytes.data(), bytes.size(), 0), static_cast<ssize_t>(bytes.size()));
        r.supervisor.poll();
    }
    Header header;
    const auto read = [&] { return ::recv(end.get(), &header, sizeof header, MSG_DONTWAIT) == 48; };
    std::uint64_t in_socket = 0;
    while (read()) ++in_socket;
    EXPECT_LT(in_socket, kLinks);
    r.supervisor.poll();
    ASSERT_TRUE(read());
    EXPECT_EQ(header.kind, Header::refuse);
    EXPECT_EQ(header.link, kLinks);
    EXPECT_FALSE(read());
}

TEST(AudioRelay, AMessageOfTheWrongSizeClosesIt) {
    using Header = aa::tools::AudioRelayHeader;
    for (const auto& [kind, size] : {std::pair{Header::stop, 52UL}, {Header::end, 52UL}, {Header::focus_written, 47UL},
                                     {Header::stop, 1UL}, {Header::deliver, 48UL}, {Header::deliver, 48UL + 19'201}}) {
        SCOPED_TRACE(size);
        Relay r;
        const auto end = r.supervisor.open();
        const Header begin{.kind = Header::begin, .link = 1}, bad{.kind = kind, .role = 1, .link = 1};
        ASSERT_EQ(::send(end.get(), &begin, sizeof begin, 0), 48);
        r.supervisor.poll();
        ASSERT_NE(r.control.session(), 0U);
        std::vector<std::byte> bytes(size);
        std::memcpy(bytes.data(), &bad, std::min(size, sizeof bad));
        ASSERT_EQ(::send(end.get(), bytes.data(), size, 0), static_cast<ssize_t>(size));
        r.supervisor.poll();
        EXPECT_LT(r.supervisor.descriptor(), 0);
        EXPECT_EQ(r.control.session(), 0U);
    }
}

// A worker that sends and never reads costs the supervisor nothing but its one
// waiting answer.
TEST(AudioRelay, AWorkerThatDoesntReadHoldsUpNobody) {
    Relay r;
    const auto grant = r.grant();
    r.turn();
    for (int i = 0; i < 5000; ++i) {
        ASSERT_TRUE(r.control.set_focus(kCore, grant, r.control.session(), i % 2 ? 1 : 5));
        ASSERT_TRUE(r.say(1, 2));
        r.supervisor.poll();
    }
    ASSERT_GE(r.supervisor.descriptor(), 0);
    EXPECT_EQ(r.totals(grant).at("guidance.submitted"), "5000");
    r.turn(); // the socket's old answers in one go, then the one that waited
    EXPECT_LE(r.focus.size(), 2U);
    EXPECT_EQ(r.focus.back(), (std::pair<std::uint32_t, bool>{1, true}));
}

TEST(AudioRelay, AWorkerWithoutItsSupervisorFails) {
    Relay r;
    r.turn();
    r.supervisor.finish();
    r.worker.poll(Clock::now());
    EXPECT_EQ(r.worker.failure(), aa::ErrorCode::transport_closed);
}

// audiod must see AA's end close with the supervisor, whatever the worker does.
TEST(AudioRelay, TheWorkerInheritsNoDescriptorOfAudiodsSocket) {
    Relay r;
    const auto grant = r.grant();
    r.turn();
    auto endpoint = r.control.open(kOwner, kCore, grant, r.control.session(), 3, 4096, Clock::now());
    ASSERT_TRUE(endpoint);
    char name[] = "/tmp/aa-relay-XXXXXX";
    ASSERT_NE(::mkdtemp(name), nullptr);
    const std::filesystem::path folder{name};
    std::ofstream{folder / "worker"} << "#!/bin/bash\nls -l /proc/$$/fd > \"${0%/*}/fds\"\nprintf '%s\\n' \"$@\" > \"${0%/*}/args\"\n";
    ASSERT_EQ(::chmod((folder / "worker").c_str(), 0700), 0);
    const auto run = [&](int relay) {
        aa::wireless_receiver::WiredWorker worker;
        EXPECT_TRUE(worker.start(folder / "worker", {{17}, "1-2.3"}, folder / "store", STDIN_FILENO,
                                 aa::config::default_video_profiles(), {}, false, {}, -1, relay));
        EXPECT_TRUE(worker.wait_exit());
        std::ifstream args{folder / "args"};
        return std::string{std::istreambuf_iterator<char>{args}, {}};
    };
    const auto relay = r.supervisor.open();
    EXPECT_EQ(run(relay.get()), run(-1)) << "the relay changed the worker's arguments";
    std::ifstream file{folder / "fds"};
    const std::string fds{std::istreambuf_iterator<char>{file}, {}};
    EXPECT_NE(fds.find(" 3 -> socket:"), std::string::npos) << fds;
    for (const int fd : {endpoint.value().fd.get(), r.control.descriptor(), r.supervisor.descriptor()}) {
        struct stat info{};
        if (fd < 0) continue;
        ASSERT_EQ(::fstat(fd, &info), 0);
        EXPECT_EQ(fds.find("[" + std::to_string(info.st_ino) + "]"), std::string::npos) << fds;
    }
    std::filesystem::remove_all(folder);
}

// Every suite with the scripted phone relies on these two habits of the A26.
TEST(ScriptedPhone, SendsPastItsWindowAndNeedsPlayAfterALoss) {
    scripted::Voices voices{{1, 2, 3}, [](const std::string&) {}};
    std::size_t sound{}, asked{};
    const auto receive = [&](std::uint8_t channel, const std::vector<std::byte>& message) {
        sound += channel == 1 && message.size() > 4096;
        asked += channel == 0;
    };
    const auto within = [&](std::chrono::milliseconds time, bool pays) {
        const auto had = sound;
        for (const auto end = Clock::now() + time; Clock::now() < end; std::this_thread::sleep_for(1ms)) {
            const auto before = sound;
            voices.step(receive);
            if (pays && sound > before) { EXPECT_TRUE(voices.credit(0, 2)); }
        }
        return sound - had;
    };
    voices.begin(receive);
    EXPECT_EQ(within(350ms, false), 1U); // the credit never comes
    EXPECT_EQ(within(300ms, false), 1U);
    voices.focus(5, true);
    EXPECT_EQ(within(60ms, false), 0U);
    voices.focus(1, true);
    EXPECT_GE(within(200ms, true), 3U);
    voices.focus(3, true);
    voices.focus(1, true);
    EXPECT_EQ(within(100ms, false), 0U);
    EXPECT_EQ(asked, 0U);
    voices.focus(3, true);
    voices.command("play", receive);
    EXPECT_EQ(asked, 1U); // for the gain that it has lost
    EXPECT_EQ(within(60ms, false), 0U);
    voices.focus(1, false);
    EXPECT_GE(within(100ms, false), 1U);
}

TEST(ScriptedPhone, RepeatsAGainAndGivesUp) {
    scripted::Voices voices{{1, 2, 3}, [](const std::string&) {}};
    int sound{}, asked{};
    const auto receive = [&](std::uint8_t channel, const std::vector<std::byte>&) {
        sound += channel == 1;
        asked += channel == 0;
    };
    voices.begin(receive);
    auto now = Clock::now();
    const auto run = [&](std::chrono::milliseconds time) {
        sound = asked = 0;
        for (const auto end = now + time; now < end; now += 5ms) voices.step(receive, now);
    };
    voices.focus(5, true);
    voices.command("focus gain", receive, now);
    run(1200ms);
    EXPECT_EQ(asked, 2);
    voices.focus(5, false); // any answer will do
    run(700ms);
    EXPECT_EQ(asked, 0);
    voices.command("focus gain", receive, now);
    EXPECT_EQ(asked, 1);
    run(6000ms);
    EXPECT_EQ(asked, scripted::Voices::kRepeats);
    voices.focus(1, true); // too late
    run(100ms);
    EXPECT_EQ(sound, 0);
    voices.command("play", receive, now);
    run(100ms);
    EXPECT_GT(sound, 0);
}

TEST(AudioRelay, TheHandoffChannelBringsTheWorkersEnd) {
    int channel[2];
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, channel), 0);
    const SharedFd ours{channel[0]}, theirs{channel[1]};
    Relay r;
    r.worker.adopt({});
    {
        const auto end = r.supervisor.open();
        ASSERT_TRUE(aa::tools::send_video_handoff_audio(ours.get(), end.get()));
    }
    auto event = aa::tools::receive_video_handoff(theirs.get(), aa::core::Milliseconds{0});
    ASSERT_TRUE(event);
    EXPECT_EQ(event.value().kind, aa::tools::VideoHandoffKind::audio);
    EXPECT_TRUE(::fcntl(event.value().audio.get(), F_GETFD) & FD_CLOEXEC);
    r.worker.adopt(event.value().audio);
    event = aa::Error{aa::ErrorCode::timeout};
    r.begin();
    ASSERT_TRUE(r.say());
    r.turn();
    EXPECT_EQ(r.ungranted(), "2048");
}

} // namespace
