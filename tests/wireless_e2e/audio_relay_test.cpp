// SPDX-License-Identifier: GPL-3.0-or-later
// The sound relay between the managed wired worker and its supervisor
// (docs/audio-handoff.md §2.3, §6.2), with the real AudioControl behind it.
// The whole path runs in tests/managed_qa/wired_audio.py.
#include "../../tools/audio_relay.hpp"
#include "../../tools/wireless-receiver/WiredWorker.hpp"
#include "../dbus/Audiod.hpp"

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
    std::vector<std::uint64_t> credits;
    std::vector<std::pair<std::uint32_t, bool>> focus;
    bool phone_busy{};
    std::uint64_t link{}, tokens{};

    Relay() {
        control.bind(core, [](const AudioEvent&) {}, [] { return Clock::now(); });
        EXPECT_TRUE(core.report_baseline_clean(*core.pending_retire_fence(ResourceKind::audio)));
        EXPECT_TRUE(core.resume_grants(kCore, core.barrier_generation(), Clock::now()));
        worker.adopt(supervisor.open());
        begin();
    }
    void begin() {
        link = worker.begin_session(1, Clock::now(), {
            [this](auto, auto token) { credits.push_back(token); },
            [this](auto state, auto unsolicited) {
                if (!phone_busy) focus.emplace_back(state, unsolicited);
                return !phone_busy;
            }});
    }
    bool say(std::uint32_t frames = 2048, audio::Byte role = 1, Clock::time_point at = Clock::now()) {
        const std::vector<audio::Byte> pcm(std::size_t{frames} * (role == 1 ? 4U : 2U), audio::Byte{7});
        ++tokens;
        return worker.deliver(link, role, tokens, 1'000'000 + tokens * 42'667, pcm, at);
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
        control.describe_grant(number, out, Clock::now());
        return out;
    }
    std::string ungranted() {
        Map out;
        control.describe_resources(out);
        return out.at("audio.ungranted.media");
    }
};

TEST(AudioRelay, SoundCrossesOnceAndEachCreditComesBackOnce) {
    Relay r;
    const auto grant = r.grant();
    r.supervisor.poll();
    auto endpoint = r.control.open(kOwner, kCore, grant, r.control.session(), 3, 4096, Clock::now());
    ASSERT_TRUE(endpoint);
    test::Audiod audiod{endpoint.value(), kCore, grant, r.control.session()};
    ASSERT_TRUE(audiod.attach());
    for (std::uint64_t i = 1; i <= 20; ++i) {
        // Latency and content time start when the worker got it, not here.
        ASSERT_TRUE(r.say(2048, 1, Clock::now() - 40ms));
        r.turn();
        ASSERT_EQ(r.credits.size(), i);
        EXPECT_EQ(r.credits.back(), i);
        audiod.read();
        audiod.present_all();
    }
    r.turn();
    EXPECT_EQ(audiod.heard[1].size(), 20U * 2048 * 4);
    EXPECT_EQ(r.totals(grant).at("media.submitted"), std::to_string(20 * 2048));
    EXPECT_GE(std::stoul(r.totals(grant).at("media.latency_max_ms")), 40U);
}

TEST(AudioRelay, ACreditForALinkThatIsOverIsDropped) {
    Relay r;
    ASSERT_TRUE(r.say());
    r.supervisor.poll(); // its credit is on the way back
    r.worker.end_session(r.link, Clock::now());
    r.begin();
    r.turn();
    EXPECT_TRUE(r.credits.empty());
    ASSERT_TRUE(r.say());
    r.turn();
    EXPECT_EQ(r.credits, std::vector<std::uint64_t>{2});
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
    EXPECT_EQ(r.focus, (std::vector<std::pair<std::uint32_t, bool>>{{3, true}}));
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

TEST(AudioRelay, AStuckSupervisorHoldsTheCreditAndNeverTheWorker) {
    Relay r;
    const auto grant = r.grant();
    r.turn();
    std::uint64_t taken = 0;
    const auto begin = Clock::now();
    for (; taken < 500 && r.say(); ++taken) r.worker.poll(Clock::now());
    EXPECT_LT(Clock::now() - begin, 500ms);
    // Far beyond one credit per role: this phone ignores its window.
    EXPECT_GE(taken, AudioRelayClient::kMaxWaiting);
    EXPECT_LT(taken, 200U);
    EXPECT_EQ(r.worker.failure(), aa::ErrorCode::protocol_malformed_message);
    EXPECT_TRUE(r.credits.empty());
    for (int i = 0; i < 20; ++i) r.turn();
    EXPECT_EQ(std::stoull(r.totals(grant).at("media.submitted")) + std::stoull(r.ungranted()), taken * 2048);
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
    send({.kind = Header::begin, .value = 1, .link = 1});
    for (int i = 0; i < 3; ++i) send({.kind = Header::deliver, .role = 2, .link = 1}, 3201 * 2);
    r.supervisor.poll();
    Header header;
    ASSERT_EQ(::recv(end.get(), &header, sizeof header, MSG_DONTWAIT), 48);
    EXPECT_EQ(header.kind, Header::refuse);
    EXPECT_LT(::recv(end.get(), &header, sizeof header, MSG_DONTWAIT), 0);
    EXPECT_GE(r.supervisor.descriptor(), 0);
}

TEST(AudioRelay, AMessageOfTheWrongSizeClosesIt) {
    using Header = aa::tools::AudioRelayHeader;
    for (const auto& [kind, size] : {std::pair{Header::stop, 52UL}, {Header::end, 52UL}, {Header::focus_written, 47UL},
                                     {Header::stop, 1UL}, {Header::deliver, 48UL}, {Header::deliver, 48UL + 19'201}}) {
        SCOPED_TRACE(size);
        Relay r;
        const auto end = r.supervisor.open();
        const Header begin{.kind = Header::begin, .value = 1, .link = 1}, bad{.kind = kind, .role = 1, .link = 1};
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

// Every credit that can be withheld comes due in one revoke, while the worker
// doesn't read: nothing is lost. A worker that stays stuck loses its relay.
TEST(AudioRelay, AStuckWorkerGetsEveryCreditDueAtOnceButNotForever) {
    Relay r;
    const auto grant = r.grant();
    std::size_t sent = 0;
    const auto add = [&](int count) {
        for (int i = 0; i < count; ++i)
            for (audio::Byte role = 1; role <= 3; ++role) {
                ++r.tokens;
                ASSERT_TRUE(r.worker.deliver(r.link, role, r.tokens, 1'000'000 + r.tokens * 100'000,
                                             std::vector<audio::Byte>(role == 1 ? 19'200 : 6'400), Clock::now()));
                r.supervisor.poll();
                ++sent;
            }
    };
    // The capacity of 10 s, then the deliveries that wait outside it.
    add(49 + 64);
    ASSERT_NE(r.control.session(), 0U);
    ASSERT_TRUE(r.core.revoke_resource(kOwner, kCore, "audio", grant, 5000, "other_app", Clock::now()));
    r.supervisor.poll();
    ASSERT_GE(r.supervisor.descriptor(), 0);
    r.turn();
    EXPECT_EQ(r.credits.size(), sent);

    // The worker sends but never reads.
    std::uint64_t taken = 0;
    for (; taken < 5000 && r.supervisor.descriptor() >= 0; ++taken) {
        ASSERT_TRUE(r.say(1, 2));
        r.supervisor.poll();
    }
    EXPECT_LT(r.supervisor.descriptor(), 0);
    EXPECT_GE(taken, AudioRelay::kMaxWaiting);
    EXPECT_LT(taken, 2000U);
    EXPECT_EQ(r.control.session(), 0U);
    Map counts;
    r.control.describe_resources(counts);
    EXPECT_GE(std::stoull(counts.at("audio.ungranted.guidance")), taken);
    r.worker.poll(Clock::now());
    EXPECT_EQ(r.worker.failure(), aa::ErrorCode::transport_closed);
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
    EXPECT_EQ(r.credits.size(), 1U);
}

} // namespace
