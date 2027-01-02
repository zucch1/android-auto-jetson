// SPDX-License-Identifier: GPL-3.0-or-later
// The audio handoff's control (docs/audio-handoff.md §§2, 5-8) over a real
// private session bus. A pump thread is the receiver, the test is the
// controller, the phone and, through Audiod, infotainment's `audiod`.
#include <aa/ipc/AudioControl.hpp>
#include <aa/ipc/ControlBusClient.hpp>
#include <aa/ipc/ControlBusService.hpp>

#include "Audiod.hpp"
#include "fakes.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <functional>
#include <mutex>
#include <poll.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

namespace {

using namespace aa::ipc;
using namespace std::chrono_literals;
using aa::ErrorCode;
using audio::Byte;
using aa::ipc::test::Audiod;
using Map = std::map<std::string, std::string>;
using Clock = std::chrono::steady_clock;
constexpr auto kAudio = ResourceKind::audio;
constexpr std::uint64_t kIncarnation = 4242;
constexpr std::uint32_t kPayload = 4096;
constexpr Byte kMedia = 1, kGuidance = 2, kSystem = 3;
const Map kTerms{{"capacity_ms", "2000"}, {"idle_hold_ms", "60"}};

class Phones final : public PhoneDirectory {
public:
    aa::core::Result<void> forget(aa::core::PhoneId) override { return aa::Error{ErrorCode::invalid_argument}; }
    aa::core::Result<void> pairing_requested(aa::core::PairingRequestId) override { return aa::Error{ErrorCode::invalid_argument}; }
    aa::core::Result<aa::core::PhoneId> pairing_confirmed(aa::core::PairingRequestId) override { return aa::Error{ErrorCode::invalid_argument}; }
    void pairing_cancelled(aa::core::PairingRequestId) override {}
    std::vector<aa::core::PairingRequestId> reap_expired() override { return {}; }
    std::vector<aa::core::PairingRequestId> take_invalidated_pairings() override { return {}; }
};

struct Rig {
    aa::ipc::test::SequencePairingIds ids;
    Phones phones;
    std::recursive_mutex lock;
    std::atomic<std::int64_t> ahead_ms{0};
    // The phone: what it was told and what it sent.
    std::vector<std::pair<std::uint32_t, bool>> focus;
    std::atomic<bool> link_busy{false};
    std::uint64_t deliveries{}, phone_us{1'000'000};
    std::array<std::uint64_t, 4> frames_sent{};
    std::array<std::vector<Byte>, 4> spoken;

    AudioControl audio{AudioPhone{
        [this](std::uint32_t state, bool unsolicited) {
            if (link_busy) return false;
            focus.emplace_back(state, unsolicited);
            return true;
        }}};
    std::optional<ControlBusService> bus;
    std::optional<ControlBusClient> controller;
    std::uint64_t registration{};
    std::atomic<bool> stop{false};
    std::thread pump;

    explicit Rig(bool managed = true, bool with_audio = true) {
        ControlBusService::Deps deps{ids, phones};
        deps.clock = [this] { return now(); };
        deps.audio = with_audio ? &audio : nullptr;
        auto started = ControlBusService::start(
            {static_cast<std::uint32_t>(::getuid()), true,
             ResourceModePolicy{managed ? ResourceMode::managed : ResourceMode::standalone, {}}, kIncarnation},
            std::move(deps));
        EXPECT_TRUE(started);
        bus.emplace(std::move(started.value()));
        if (auto* core = bus->service().resource_grants()) {
            for (const auto kind : kAllResources)
                EXPECT_TRUE(core->report_baseline_clean(*core->pending_retire_fence(kind)));
        }
        pump = std::thread{[this] {
            while (!stop) {
                {
                    const std::scoped_lock held{lock};
                    (void)bus->cycle(aa::core::Milliseconds{1});
                    audio.poll(now());
                }
                std::this_thread::sleep_for(100us); // let the test take the lock
            }
        }};
        connect();
        if (managed) resume();
    }
    ~Rig() {
        stop = true;
        pump.join();
    }
    Clock::time_point now() const { return Clock::now() + std::chrono::milliseconds{ahead_ms}; }
    void skip(std::chrono::milliseconds time) { ahead_ms += time.count(); }

    void connect() {
        auto client = ControlBusClient::connect(ControlBusClient::Signals::subscribe, true);
        ASSERT_TRUE(client);
        controller.emplace(std::move(client.value()));
        const auto id = controller->register_consumer(BusName{"org.custom.AudioTest"});
        ASSERT_TRUE(id);
        registration = id.value().value;
    }
    void resume() {
        const auto state = resources();
        ASSERT_TRUE(controller->resume_grants(kIncarnation, std::stoull(state.at("barrier"))));
    }
    Map resources() {
        auto state = controller->get_resources();
        EXPECT_TRUE(state);
        return state ? state.value() : Map{};
    }
    std::string state() { return resources().at("audio.state"); }
    Map totals(std::uint64_t grant) {
        auto state = controller->get_grant(kIncarnation, "audio", grant);
        EXPECT_TRUE(state) << grant;
        return state ? state.value() : Map{};
    }
    std::uint64_t grant(std::uint64_t replaces = 0, const Map& terms = kTerms) {
        const auto number = controller->grant_resource(kIncarnation, "audio", 0, replaces, terms);
        EXPECT_TRUE(number);
        return number ? number.value() : 0;
    }
    std::uint64_t begin() {
        const std::scoped_lock held{lock};
        return audio.begin_session(now());
    }
    void hang_up() {
        const std::scoped_lock held{lock};
        audio.end_session(audio.session(), now());
    }
    // One delivery with its own samples.
    bool say(Byte role, std::uint32_t frames, std::optional<std::uint64_t> stamp = {}) {
        const std::scoped_lock held{lock};
        std::vector<Byte> pcm(std::size_t{frames} * (role == kMedia ? 4U : 2U));
        for (std::size_t i = 0; i < pcm.size(); ++i) pcm[i] = static_cast<Byte>(deliveries * 31 + i * 7 + role);
        const auto us = stamp.value_or(phone_us + frames_sent[role] * 1'000'000 / audio::rate(role));
        ++deliveries;
        frames_sent[role] += frames;
        spoken[role].insert(spoken[role].end(), pcm.begin(), pcm.end());
        return audio.deliver(audio.session(), role, us, pcm, now());
    }
    void stop_channel(Byte role) {
        const std::scoped_lock held{lock};
        audio.stop(audio.session(), role);
    }
    void ask(std::uint32_t type) {
        const std::scoped_lock held{lock};
        audio.phone_focus(audio.session(), type, now());
    }
    std::vector<std::pair<std::uint32_t, bool>> told() {
        const std::scoped_lock held{lock};
        return std::exchange(focus, {});
    }
    Audiod open(std::uint64_t grant, std::uint64_t session) {
        auto endpoint = controller->open_audio(kIncarnation, grant, session, 3, kPayload);
        EXPECT_TRUE(endpoint);
        return Audiod{endpoint ? endpoint.value() : AudioEndpoint{}, kIncarnation, grant, session};
    }
    Audiod attached(std::uint64_t grant, std::uint64_t session) {
        auto audiod = open(grant, session);
        EXPECT_TRUE(audiod.attach());
        EXPECT_TRUE(until([&] { return state() == "active"; }));
        return audiod;
    }
    bool until(const std::function<bool()>& done, std::chrono::milliseconds limit = 2s) {
        for (const auto end = Clock::now() + limit; Clock::now() < end; std::this_thread::sleep_for(1ms))
            if (done()) return true;
        return done();
    }
    // Everything the audio unit has to do has been done.
    void settle() { std::this_thread::sleep_for(5ms); }
    aa::core::Result<void> confirm(std::uint64_t grant, std::uint64_t session, std::string_view proof = "cancelled") {
        return controller->confirm_audio_retired(kIncarnation, grant, session, proof);
    }
    bool revoke(std::uint64_t grant, std::uint32_t deadline = 5000) {
        return controller->revoke_resource(kIncarnation, "audio", grant, deadline, "other_app").has_value();
    }
    // Skips to the next signal of this kind.
    ControlBusClient::ContractSignal signal(std::string_view member, std::string_view state = {}) {
        for (const auto end = Clock::now() + 2s; Clock::now() < end;) {
            auto next = controller->wait_signal(aa::core::Milliseconds{50});
            if (next && next.value().member == member && (state.empty() || next.value().resource_state == state))
                return next.value();
        }
        ADD_FAILURE() << "no " << member << ' ' << state;
        return {};
    }
};

std::uint64_t number(const Map& map, const std::string& key) { return std::stoull(map.at(key)); }

// §6.1, for a retired grant.
void expect_settled(const Map& t, std::string role, std::uint64_t submitted) {
    role += '.';
    EXPECT_EQ(number(t, role + "submitted"), submitted);
    EXPECT_EQ(number(t, role + "held"), 0U);
    EXPECT_EQ(number(t, role + "presented") + number(t, role + "output_lost") + number(t, role + "unreported") +
                  number(t, role + "aa_cancel") + number(t, role + "output_cancel"), submitted);
}

ErrorCode code(const auto& result) { return result ? ErrorCode{} : result.error().code(); }

TEST(AudioBus, NormalSequence) {
    Rig rig;
    auto other = ControlBusClient::connect(ControlBusClient::Signals::subscribe);
    ASSERT_TRUE(other);
    const auto caps = rig.controller->get_extended_capabilities().value();
    EXPECT_EQ(caps.at("audio.handoff.draft"), "2");
    EXPECT_EQ(caps.at("audio.handoff.video"), "idle");
    EXPECT_FALSE(rig.controller->get_capabilities().value().contains("audio.handoff.draft"));

    const auto grant = rig.grant();
    EXPECT_EQ(rig.resources().at("audio.session"), "0");
    const auto session = rig.begin();
    auto event = rig.signal("AudioStateChanged", "unattached");
    EXPECT_EQ(event.session, session);
    EXPECT_EQ(event.grant_number, grant);
    EXPECT_EQ(event.incarnation, kIncarnation);
    EXPECT_EQ(event.registration.value, rig.registration);

    // The sound waits in AA.
    EXPECT_TRUE(rig.say(kMedia, 2048));
    EXPECT_TRUE(rig.say(kMedia, 2048));
    EXPECT_TRUE(rig.say(kGuidance, 1024));
    auto audiod = rig.open(grant, session);
    EXPECT_EQ(rig.state(), "acquiring");
    EXPECT_NE(::fcntl(audiod.fd(), F_GETFD) & FD_CLOEXEC, 0);
    EXPECT_NE(::fcntl(audiod.fd(), F_GETFL) & O_NONBLOCK, 0);
    rig.settle();
    audiod.read();
    EXPECT_EQ(audiod.records, 0); // nothing before ATTACH
    ASSERT_TRUE(audiod.attach());
    event = rig.signal("AudioStateChanged", "flowing");
    EXPECT_EQ(event.reason, "attached");
    EXPECT_EQ(rig.state(), "active");
    EXPECT_EQ(rig.resources().at("audio.stream_state"), "flowing");

    for (int i = 0; i < 40; ++i) EXPECT_TRUE(rig.say(kMedia, 2048));
    rig.stop_channel(kGuidance);
    EXPECT_TRUE(rig.until([&] { audiod.read(); return audiod.streams.size() == 2 && audiod.streams.begin()->second.frames == 42 * 2048; }));
    EXPECT_EQ(audiod.heard, rig.spoken);
    EXPECT_EQ(audiod.streams.rbegin()->second.end, 1U);
    audiod.present_all();
    audiod.settle_all();
    EXPECT_TRUE(rig.until([&] { return number(rig.totals(grant), "media.presented") == 42 * 2048; }));
    const auto totals = rig.totals(grant);
    EXPECT_EQ(totals.at("state"), "active");
    EXPECT_EQ(totals.at("guidance.presented"), "1024");
    EXPECT_EQ(totals.at("media.overflow"), "0");
    EXPECT_LT(number(totals, "media.latency_max_ms"), 2000U);

    // Neither audio signal is a broadcast.
    while (auto seen = other.value().wait_signal(aa::core::Milliseconds{20}))
        EXPECT_EQ(seen.value().member.find("Audio"), std::string::npos) << seen.value().member;
}

TEST(AudioBus, TermsAreExact) {
    Rig rig;
    for (const Map& terms : {Map{}, Map{{"capacity_ms", "4000"}}, Map{{"idle_hold_ms", "60"}},
                             Map{{"capacity_ms", "1999"}, {"idle_hold_ms", "60"}},
                             Map{{"capacity_ms", "10001"}, {"idle_hold_ms", "60"}},
                             Map{{"capacity_ms", "4000"}, {"idle_hold_ms", "301"}},
                             Map{{"capacity_ms", "04000"}, {"idle_hold_ms", "60"}},
                             Map{{"capacity_ms", "4000ms"}, {"idle_hold_ms", "60"}},
                             Map{{"capacity_ms", "4000"}, {"idle_hold_ms", "-1"}},
                             Map{{"capacity_ms", "4000"}, {"idle_hold_ms", "60"}, {"retire_ms", "900"}}})
        EXPECT_EQ(code(rig.controller->grant_resource(kIncarnation, "audio", 0, 0, terms)), ErrorCode::ipc_malformed_request);
    EXPECT_EQ(code(rig.controller->grant_resource(1, "audio", 0, 0, {})), ErrorCode::ipc_stale_incarnation);
    EXPECT_EQ(rig.state(), "idle");
    EXPECT_TRUE(rig.controller->grant_resource(kIncarnation, "wifi", 0, 0, {})); // other resources keep theirs
    EXPECT_NE(rig.grant(0, {{"capacity_ms", "10000"}, {"idle_hold_ms", "0"}}), 0U);
}

TEST(AudioBus, AnAttemptWithoutAttachIsRetiredAlone) {
    Rig rig;
    const auto grant = rig.grant();
    const auto session = rig.begin();
    (void)rig.signal("AudioStateChanged", "unattached");
    EXPECT_TRUE(rig.say(kMedia, 2048));
    for (const auto* cause : {"attach_timeout", "attach_eof", "attach_protocol"}) {
        auto audiod = rig.open(grant, session);
        if (std::string_view{cause} == "attach_timeout") rig.skip(2001ms);
        if (std::string_view{cause} == "attach_eof") audiod.close();
        if (std::string_view{cause} == "attach_protocol") { EXPECT_TRUE(audiod.garbage()); }
        EXPECT_EQ(rig.signal("ResourceChanged", "granted").reason, cause);
        EXPECT_EQ(rig.signal("AudioStateChanged", "unattached").reason, cause);
        EXPECT_EQ(rig.state(), "granted");
        EXPECT_TRUE(rig.confirm(grant, session)); // not needed, and does nothing
    }
    // The queue stayed, and the next attempt gets all of it.
    auto audiod = rig.attached(grant, session);
    EXPECT_TRUE(rig.until([&] { audiod.read(); return audiod.heard[kMedia] == rig.spoken[kMedia]; }));
}

TEST(AudioBus, AttachFoundAtTheDeadlineWins) {
    Rig rig;
    const auto grant = rig.grant();
    const auto session = rig.begin();
    auto audiod = rig.open(grant, session);
    {
        const std::scoped_lock held{rig.lock}; // the receiver is late
        EXPECT_TRUE(audiod.attach());
        rig.skip(5000ms);
    }
    EXPECT_TRUE(rig.until([&] { return rig.state() == "active"; }));
}

TEST(AudioBus, AttachAfterTheEndChangesNothing) {
    for (const int ending : {0, 1, 2}) {
        Rig rig;
        const auto grant = rig.grant();
        const auto session = rig.begin();
        auto audiod = rig.open(grant, session);
        {
            const std::scoped_lock held{rig.lock};
            EXPECT_TRUE(audiod.attach());
            auto& service = rig.bus->service();
            auto& core = *service.resource_grants();
            const aa::core::ConsumerId owner{rig.registration};
            if (ending == 0) { EXPECT_TRUE(core.revoke_resource(owner, kIncarnation, "audio", grant, 5000, "user", rig.now())); }
            if (ending == 1) { EXPECT_TRUE(core.release_all(owner, kIncarnation, 5000, "sleep", rig.now())); }
            if (ending == 2) rig.audio.end_session(session, rig.now());
        }
        // Nothing was sent, so infotainment owes no proof.
        EXPECT_EQ(rig.state(), ending == 2 ? "granted" : "idle") << ending;
        rig.settle();
        audiod.read();
        EXPECT_TRUE(audiod.eof);
        EXPECT_EQ(audiod.records, 0);
    }
}

TEST(AudioBus, EveryCallIsFenced) {
    Rig rig;
    auto& bus = *rig.controller;
    const auto grant = rig.grant();
    const auto open = [&](std::uint64_t incarnation, std::uint64_t number, std::uint64_t session,
                          std::uint32_t version, std::uint32_t payload) {
        return code(bus.open_audio(incarnation, number, session, version, payload));
    };
    constexpr auto stale = ErrorCode::ipc_stale_state, old = ErrorCode::ipc_stale_incarnation,
                   bad = ErrorCode::ipc_malformed_request;
    EXPECT_EQ(open(kIncarnation, grant, 1, 3, kPayload), stale); // no session yet
    const auto session = rig.begin();
    EXPECT_EQ(open(1, grant, session, 3, kPayload), old);
    EXPECT_EQ(open(kIncarnation, grant + 1, session, 3, kPayload), stale);
    EXPECT_EQ(open(kIncarnation, grant, session + 1, 3, kPayload), stale);
    for (const std::uint32_t version : {0U, 1U, 2U, 4U}) EXPECT_EQ(open(kIncarnation, grant, session, version, kPayload), bad);
    for (const std::uint32_t payload : {0U, 1020U, 1026U, 8196U}) EXPECT_EQ(open(kIncarnation, grant, session, 3, payload), bad);
    EXPECT_EQ(rig.state(), "granted");

    EXPECT_EQ(code(bus.confirm_audio_retired(1, grant, session, "drained")), old);
    EXPECT_EQ(code(rig.confirm(grant, session, "done")), bad);
    EXPECT_EQ(code(rig.confirm(grant + 1, session)), bad);
    EXPECT_EQ(code(rig.confirm(grant, session + 1)), bad);
    EXPECT_EQ(code(rig.confirm(grant, 0)), bad);

    auto audiod = rig.attached(grant, session);
    EXPECT_EQ(open(kIncarnation, grant, session, 3, kPayload), stale); // one at a time
    EXPECT_EQ(code(rig.confirm(grant, session)), stale);               // still in use
    rig.hang_up();
    EXPECT_EQ(rig.resources().at("audio.retiring_grant"), std::to_string(grant));
    EXPECT_EQ(rig.resources().at("audio.retiring_session"), std::to_string(session));
    const auto next = rig.begin();
    EXPECT_GT(next, session);
    EXPECT_EQ(open(kIncarnation, grant, next, 3, kPayload), stale); // still retiring
    audiod.close();
    EXPECT_TRUE(rig.confirm(grant, session));
    EXPECT_TRUE(rig.until([&] { return rig.state() == "granted"; }));
    EXPECT_EQ(rig.resources().at("audio.retiring_grant"), "0");
    EXPECT_EQ(open(kIncarnation, grant, session, 3, kPayload), stale); // the old session
    EXPECT_TRUE(bus.release_all(kIncarnation, 5000, "sleep"));
    EXPECT_EQ(open(kIncarnation, grant, next, 3, kPayload), stale); // the barrier
    EXPECT_EQ(rig.state(), "idle");
}

TEST(AudioBus, WithoutTheHandoffEveryMemberRefuses) {
    for (const bool managed : {false, true}) {
        Rig rig{managed, false};
        auto& bus = *rig.controller;
        constexpr auto refused = ErrorCode::session_illegal_transition;
        EXPECT_EQ(code(bus.open_audio(kIncarnation, 1, 1, 3, kPayload)), refused);
        EXPECT_EQ(code(bus.confirm_audio_retired(kIncarnation, 1, 1, "drained")), refused);
        EXPECT_EQ(code(bus.reply_audio_focus(kIncarnation, 1, 1, 1, 1, 1)), refused);
        EXPECT_EQ(code(bus.set_audio_focus(kIncarnation, 1, 1, 1)), refused);
        EXPECT_FALSE(bus.get_extended_capabilities().value().contains("audio.handoff.draft"));
        if (!managed) continue;
        EXPECT_FALSE(rig.resources().contains("audio.session"));
        EXPECT_TRUE(bus.grant_resource(kIncarnation, "audio", 0, 0, {})); // a plain grant, as before
    }
    // And only the active registration may call them.
    Rig rig;
    auto other = ControlBusClient::connect(ControlBusClient::Signals::ignore, true);
    EXPECT_EQ(code(other.value().open_audio(kIncarnation, 1, 1, 3, kPayload)), ErrorCode::ipc_peer_unauthorized);
}

// §5: every delivery is taken or counted as overflow, and the sound comes back
// as a new stream once half the capacity is free.
TEST(AudioBus, AFullGrantDropsCountsAndComesBack) {
    Rig rig;
    const auto grant = rig.grant();
    auto audiod = rig.attached(grant, rig.begin());
    for (int i = 0; i < 20; ++i) EXPECT_TRUE(rig.say(kMedia, 4800)); // 2000 ms
    EXPECT_EQ(rig.signal("AudioStateChanged", "pressure").reason, "media");
    EXPECT_EQ(rig.totals(grant).at("media.overflow"), "0");
    for (int i = 0; i < 3; ++i) EXPECT_TRUE(rig.say(kMedia, 4800));
    for (int i = 0; i < 10; ++i) EXPECT_TRUE(rig.say(kSystem, 320)); // other roles go on
    EXPECT_TRUE(rig.until([&] { audiod.read(); return audiod.heard[kMedia].size() == 96'000 * 4; }));
    ASSERT_EQ(audiod.streams.size(), 2U);
    const auto first = audiod.streams.begin()->first;
    EXPECT_TRUE(rig.until([&] { audiod.read(); return audiod.streams.at(first).end == 6; }));
    EXPECT_TRUE(audiod.report(first, 47'999));
    rig.settle();
    EXPECT_TRUE(rig.say(kMedia, 1600));
    EXPECT_EQ(number(rig.totals(grant), "media.overflow"), 3U * 4800 + 1600);
    EXPECT_TRUE(audiod.report(first, 48'000));
    rig.settle();
    EXPECT_TRUE(rig.say(kMedia, 1600));
    EXPECT_TRUE(rig.say(kMedia, 1600));
    EXPECT_TRUE(rig.until([&] { audiod.read(); return audiod.streams.size() == 3 && audiod.streams.rbegin()->second.frames == 3200; }));
    EXPECT_EQ(audiod.streams.rbegin()->second.epoch, 1U);
    EXPECT_EQ(audiod.streams.rbegin()->second.end, 0U);
    const auto totals = rig.totals(grant);
    EXPECT_EQ(number(totals, "media.submitted") + number(totals, "media.overflow"), rig.frames_sent[kMedia]);
    EXPECT_EQ(totals.at("media.suspected"), "0");
    EXPECT_EQ(totals.at("system.overflow"), "0");
}

TEST(AudioBus, RevokeAtAFullQueueThenANewGrantPlays) {
    Rig rig;
    auto grant = rig.grant();
    const auto session = rig.begin();
    auto audiod = rig.attached(grant, session);
    for (int i = 0; i < 25; ++i) EXPECT_TRUE(rig.say(kMedia, 4800));
    EXPECT_TRUE(rig.revoke(grant));
    EXPECT_EQ(rig.state(), "revoking");
    EXPECT_EQ(rig.told(), (std::vector<std::pair<std::uint32_t, bool>>{{5, true}}));
    // The phone may go on, and what it says now belongs to no grant.
    EXPECT_TRUE(rig.say(kMedia, 4800));
    EXPECT_TRUE(rig.say(kMedia, 4800));
    EXPECT_EQ(rig.resources().at("audio.ungranted.media"), "9600");
    EXPECT_TRUE(rig.until([&] { audiod.read(); return audiod.eof; }));
    const auto& stream = audiod.streams.begin()->second;
    EXPECT_TRUE(stream.end == 2 || stream.end == 6 || stream.end == 0); // END only if the socket took it
    audiod.settle_all();
    audiod.close();
    EXPECT_TRUE(rig.confirm(grant, session));
    EXPECT_TRUE(rig.until([&] { return rig.state() == "idle"; }));
    const auto totals = rig.totals(grant);
    EXPECT_EQ(totals.at("state"), "released");
    expect_settled(totals, "media", 20 * 4800);
    EXPECT_EQ(totals.at("media.overflow"), std::to_string(5 * 4800));
    EXPECT_EQ(number(totals, "media.output_cancel"), stream.frames);
    EXPECT_EQ(number(totals, "media.unreported"), 0U);
    EXPECT_EQ(number(totals, "media.aa_cancel"), 20 * 4800 - stream.frames);

    grant = rig.grant();
    EXPECT_TRUE(rig.say(kMedia, 2048));
    auto next = rig.attached(grant, session);
    EXPECT_TRUE(rig.say(kMedia, 2048));
    EXPECT_TRUE(rig.until([&] { next.read(); return next.heard[kMedia].size() == 4096 * 4; }));
}

TEST(AudioBus, ProofsComeInAnyOrderAndLate) {
    for (const bool infotainment_first : {true, false}) {
        for (const bool late : {false, true}) {
            Rig rig;
            const auto grant = rig.grant();
            const auto session = rig.begin();
            auto audiod = rig.attached(grant, session);
            EXPECT_TRUE(rig.say(kMedia, 2048));
            EXPECT_TRUE(rig.revoke(grant, 300));
            if (late) {
                rig.skip(400ms);
                EXPECT_EQ(rig.state(), "unproven");
                EXPECT_EQ(rig.totals(grant).at("reason"), "deadline_missed");
            }
            const auto pending = late ? "unproven" : "revoking";
            if (infotainment_first) {
                EXPECT_TRUE(rig.confirm(grant, session, "drained"));
                EXPECT_TRUE(rig.confirm(grant, session, "drained"));
                rig.settle();
                EXPECT_EQ(rig.state(), pending); // AA still holds the endpoint
                audiod.close();
            } else {
                audiod.close();
                rig.settle();
                EXPECT_EQ(rig.state(), pending);
                EXPECT_TRUE(rig.confirm(grant, session));
            }
            EXPECT_TRUE(rig.until([&] { return rig.state() == "idle"; }));
            EXPECT_TRUE(rig.confirm(grant, session)); // twice is fine
            const auto totals = rig.totals(grant);
            EXPECT_EQ(totals.at("state"), "released");
            expect_settled(totals, "media", 2048);
            EXPECT_EQ(totals.at("media.unreported"), "2048"); // it never reported
        }
    }
}

TEST(AudioBus, TheLossIsPartOfTheProof) {
    Rig rig;
    const auto grant = rig.grant();
    rig.begin();
    rig.link_busy = true;
    EXPECT_TRUE(rig.revoke(grant));
    EXPECT_EQ(rig.state(), "revoking");
    rig.link_busy = false;
    EXPECT_TRUE(rig.until([&] { return rig.state() == "idle"; }));
    EXPECT_EQ(rig.told().size(), 1U);
    const auto second = rig.grant();
    rig.link_busy = true;
    EXPECT_TRUE(rig.revoke(second));
    rig.hang_up(); // or the link is gone
    EXPECT_TRUE(rig.until([&] { return rig.state() == "idle"; }));
}

// §7.1: one endpoint, two causes, both orders. The second one only changes
// where the grant goes.
enum class End { session, revoke, release_all, registration, replace };
class AudioEndings : public testing::TestWithParam<std::tuple<End, End, bool>> {};

TEST_P(AudioEndings, TheEndpointIsRetiredOnce) {
    const auto [first, second, confirm_between] = GetParam();
    Rig rig;
    const auto grant = rig.grant();
    const auto session = rig.begin();
    auto audiod = rig.attached(grant, session);
    for (int i = 0; i < 20; ++i) EXPECT_TRUE(rig.say(kMedia, 4800));
    std::uint64_t replacement = 0;
    const auto end = [&](End cause) {
        switch (cause) {
        case End::session: rig.hang_up(); break;
        // Not the next registration's to revoke, and already on its way.
        case End::revoke: EXPECT_EQ(rig.revoke(grant), rig.registration == 1); break;
        case End::release_all: EXPECT_TRUE(rig.controller->release_all(kIncarnation, 4000, "sleep")); break;
        case End::registration:
            rig.controller.reset(); // a crash: nothing was unregistered
            EXPECT_TRUE(rig.until([&] {
                const std::scoped_lock held{rig.lock};
                return rig.bus->service().registered_consumer().value == 0;
            }));
            rig.connect();
            break;
        case End::replace: {
            const auto made = rig.controller->grant_resource(kIncarnation, "audio", 0, grant, kTerms);
            if (made) replacement = made.value();
            break;
        }
        }
    };
    end(first);
    if (confirm_between) { EXPECT_TRUE(rig.confirm(grant, session)); }
    end(second);
    const auto has = [&, a = first, b = second](End cause) { return a == cause || b == cause; };
    const bool retired = has(End::revoke) || has(End::release_all) || has(End::registration);
    EXPECT_TRUE(rig.until([&] { audiod.read(); return audiod.eof; }));
    audiod.settle_all();
    audiod.close();
    if (!confirm_between) { EXPECT_TRUE(rig.confirm(grant, session)); }
    // A later revoke, a barrier or the registration's end cancels a replacement.
    // After any of them, a replacement can't even be asked for.
    const std::string expected = retired ? "idle" : "granted";
    EXPECT_TRUE(rig.until([&] { return rig.state() == expected; })) << rig.state();
    EXPECT_EQ(rig.resources().at("audio.grant"), retired ? "0" : std::to_string(replacement ? replacement : grant));
    EXPECT_EQ(rig.resources().at("audio.retiring_grant"), "0");
    const auto totals = rig.totals(grant);
    expect_settled(totals, "media", 20 * 4800);
    EXPECT_EQ(number(totals, "media.unreported"), 0U);

    // And nothing is left behind: the next use plays.
    if (has(End::release_all) || has(End::registration)) rig.resume();
    const auto next = rig.state() == "granted" ? number(rig.resources(), "audio.grant") : rig.grant();
    const auto again = rig.begin();
    EXPECT_TRUE(rig.say(kMedia, 2048));
    auto player = rig.attached(next, again);
    EXPECT_TRUE(rig.until([&] { player.read(); return player.heard[kMedia].size() == 2048 * 4; }));
}

INSTANTIATE_TEST_SUITE_P(Pairs, AudioEndings, testing::Combine(
    testing::Values(End::session, End::revoke, End::release_all, End::registration, End::replace),
    testing::Values(End::session, End::revoke, End::release_all, End::registration, End::replace),
    testing::Bool()));

TEST(AudioBus, TheEarliestDeadlineCounts) {
    Rig rig;
    const auto grant = rig.grant();
    auto audiod = rig.attached(grant, rig.begin());
    EXPECT_TRUE(rig.revoke(grant, 60'000));
    rig.controller.reset();
    EXPECT_TRUE(rig.until([&] { const std::scoped_lock held{rig.lock}; return rig.bus->service().registered_consumer().value == 0; }));
    rig.connect();
    EXPECT_EQ(rig.state(), "revoking");
    rig.skip(5001ms);
    EXPECT_EQ(rig.state(), "unproven");
}

TEST(AudioBus, SessionEndsBeforeOpenAudio) {
    Rig rig;
    const auto grant = rig.grant();
    const auto session = rig.begin();
    for (int i = 0; i < 30; ++i) EXPECT_TRUE(rig.say(kMedia, 4800));
    rig.hang_up();
    EXPECT_EQ(rig.state(), "granted");
    auto totals = rig.totals(grant);
    expect_settled(totals, "media", 20 * 4800);
    EXPECT_EQ(number(totals, "media.aa_cancel"), 20U * 4800);
    EXPECT_TRUE(rig.confirm(grant, session)); // nothing to confirm
    EXPECT_EQ(totals.at("media.overflow"), std::to_string(10 * 4800));
    const auto again = rig.begin();
    for (int i = 0; i < 4; ++i) EXPECT_TRUE(rig.say(kGuidance, 3200));
    auto audiod = rig.attached(grant, again);
    EXPECT_TRUE(rig.until([&] { audiod.read(); return audiod.heard[kGuidance].size() == 4 * 6400; }));
}

// Its sound shares the budget with what the old endpoint still holds.
TEST(AudioBus, ANewSessionWaitsForTheOldEndpoint) {
    enum class Then { opens, revoked, ends_too };
    for (const auto then : {Then::opens, Then::revoked, Then::ends_too}) {
        Rig rig;
        const auto grant = rig.grant();
        const auto session = rig.begin();
        auto audiod = rig.attached(grant, session);
        for (int i = 0; i < 10; ++i) EXPECT_TRUE(rig.say(kMedia, 4800));
        EXPECT_TRUE(rig.until([&] { audiod.read(); return audiod.heard[kMedia].size() == 48'000 * 4; }));
        rig.hang_up();
        const auto next = rig.begin();
        for (int i = 0; i < 12; ++i) EXPECT_TRUE(rig.say(kMedia, 4800));
        auto totals = rig.totals(grant);
        EXPECT_EQ(totals.at("media.held"), "96000");
        EXPECT_EQ(totals.at("media.overflow"), "9600");
        if (then == Then::revoked) {
            EXPECT_TRUE(rig.revoke(grant));
            EXPECT_TRUE(rig.say(kMedia, 1024));
            EXPECT_EQ(rig.resources().at("audio.ungranted.media"), "1024");
        }
        if (then == Then::ends_too) rig.hang_up();
        if (then != Then::opens) { EXPECT_EQ(rig.totals(grant).at("media.held"), "48000"); }
        EXPECT_TRUE(rig.until([&] { audiod.read(); return audiod.eof; }));
        audiod.settle_all();
        audiod.close();
        EXPECT_TRUE(rig.confirm(grant, session));
        EXPECT_TRUE(rig.until([&] { return rig.state() == (then == Then::revoked ? "idle" : "granted"); }));
        if (then != Then::opens) {
            expect_settled(rig.totals(grant), "media", 96'000);
            EXPECT_EQ(rig.totals(grant).at("media.aa_cancel"), "48000");
            continue;
        }
        EXPECT_TRUE(rig.say(kMedia, 1024)); // half is free again
        auto player = rig.attached(grant, next);
        EXPECT_TRUE(rig.until([&] { player.read(); return player.streams.size() == 2 && player.heard[kMedia].size() == (48'000 + 1024) * 4; }));
        EXPECT_EQ(player.streams.begin()->second.end, 6U);
        EXPECT_EQ(rig.resources().at("audio.ungranted.media"), "0");
    }
}

// What the old session didn't send makes room at once, however long its audiod drains.
TEST(AudioBus, AnOldEndpointHoldsOnlyWhatItGot) {
    Rig rig;
    const auto grant = rig.grant();
    const auto session = rig.begin();
    auto audiod = rig.attached(grant, session);
    for (int i = 0; i < 20; ++i) EXPECT_TRUE(rig.say(kMedia, 4800)); // it reads none of it
    rig.settle();
    rig.hang_up();
    const auto next = rig.begin();
    const auto sent = number(rig.totals(grant), "media.held");
    EXPECT_GT(sent, 0U);
    EXPECT_LT(sent, 48'000U);
    for (int i = 0; i < 10; ++i) EXPECT_TRUE(rig.say(kMedia, 4800));
    auto totals = rig.totals(grant);
    EXPECT_EQ(totals.at("media.overflow"), "0");
    EXPECT_EQ(number(totals, "media.held"), sent + 48'000);
    EXPECT_EQ(number(totals, "media.aa_cancel"), 96'000 - sent);
    EXPECT_TRUE(rig.until([&] { audiod.read(); return audiod.eof; }));
    audiod.settle_all();
    audiod.close();
    EXPECT_TRUE(rig.confirm(grant, session));
    EXPECT_TRUE(rig.until([&] { return rig.state() == "granted"; }));
    totals = rig.totals(grant);
    EXPECT_EQ(number(totals, "media.held"), 48'000U);
    EXPECT_EQ(number(totals, "media.aa_cancel"), 96'000 - sent);
    auto player = rig.attached(grant, next);
    EXPECT_TRUE(rig.until([&] { player.read(); return player.heard[kMedia].size() == 48'000 * 4; }));
}

TEST(AudioBus, AudiodDiesAtEachStep) {
    for (const int step : {1, 2, 3}) {
        Rig rig;
        const auto grant = rig.grant();
        const auto session = rig.begin();
        auto audiod = rig.attached(grant, session);
        for (int i = 0; i < 5; ++i) EXPECT_TRUE(rig.say(kMedia, 4800));
        std::uint64_t presented = 0;
        if (step == 1) audiod.read(3); // in the middle of a delivery
        if (step == 2) {               // after a report, with records unread
            EXPECT_TRUE(rig.until([&] { audiod.read(); return audiod.heard[kMedia].size() == 5 * 4800 * 4; }));
            presented = 5000;
            EXPECT_TRUE(audiod.report(1, presented));
            EXPECT_TRUE(rig.say(kMedia, 4800));
            rig.settle();
        }
        if (step == 3) {
            EXPECT_TRUE(rig.revoke(grant)); // before its final report
            audiod.read();
        }
        audiod.close();
        if (step != 3) {
            EXPECT_EQ(rig.signal("AudioStateChanged", "eof").session, session);
            EXPECT_EQ(rig.state(), "active");
            for (int i = 0; i < 20; ++i) EXPECT_TRUE(rig.say(kMedia, 4800)); // queues until full
            EXPECT_EQ(number(rig.totals(grant), "media.aa_cancel"), 0U);
            EXPECT_TRUE(rig.confirm(grant, session)); // its end is already closed
            EXPECT_TRUE(rig.revoke(grant));
        } else {
            EXPECT_TRUE(rig.confirm(grant, session));
        }
        EXPECT_TRUE(rig.until([&] { return rig.state() == "idle"; })) << step;
        const auto totals = rig.totals(grant);
        expect_settled(totals, "media", rig.frames_sent[kMedia] - number(totals, "media.overflow"));
        EXPECT_EQ(number(totals, "media.overflow") > 0, step != 3);
        EXPECT_EQ(number(totals, "media.presented"), presented);
        EXPECT_GT(number(totals, "media.unreported"), 0U);
        auto next = rig.attached(rig.grant(), session);
        EXPECT_TRUE(rig.say(kMedia, 2048));
        EXPECT_TRUE(rig.until([&] { next.read(); return next.heard[kMedia].size() == 2048 * 4; }));
    }
}

TEST(AudioBus, AProtocolFaultEndsTheEndpointOnly) {
    Rig rig;
    const auto grant = rig.grant();
    const auto session = rig.begin();
    auto audiod = rig.attached(grant, session);
    EXPECT_TRUE(rig.say(kMedia, 2048));
    rig.settle();
    EXPECT_TRUE(audiod.garbage());
    EXPECT_EQ(rig.signal("AudioStateChanged", "fault").reason, "protocol");
    audiod.read();
    EXPECT_TRUE(audiod.eof);
    EXPECT_TRUE(rig.say(kMedia, 2048));
    EXPECT_TRUE(rig.revoke(grant));
    EXPECT_EQ(rig.state(), "revoking");
    EXPECT_TRUE(rig.confirm(grant, session));
    EXPECT_TRUE(rig.until([&] { return rig.state() == "idle"; }));
    const auto totals = rig.totals(grant);
    EXPECT_EQ(totals.at("media.unreported"), "2048");
    EXPECT_EQ(totals.at("media.aa_cancel"), "2048");
}

TEST(AudioBus, TheNextRegistrationConfirmsForTheLostOne) {
    Rig rig;
    const auto wifi = rig.controller->grant_resource(kIncarnation, "wifi", 0, 0, {}).value();
    const auto before = rig.grant();
    EXPECT_TRUE(rig.revoke(before)); // released, and never attached
    const auto grant = rig.grant();
    const auto session = rig.begin();
    auto audiod = rig.attached(grant, session);
    EXPECT_TRUE(rig.say(kMedia, 2048));
    rig.settle();
    rig.controller.reset();
    EXPECT_TRUE(rig.until([&] { audiod.read(); return audiod.eof; }));
    EXPECT_EQ(audiod.streams.begin()->second.end, 3U); // the session ended with it
    rig.connect();
    EXPECT_EQ(rig.resources().at("audio.retiring_grant"), std::to_string(grant));
    EXPECT_EQ(rig.resources().at("audio.session"), "0");
    EXPECT_EQ(rig.totals(grant).at("state"), "revoking");
    // Only this one grant, and only these two calls.
    EXPECT_EQ(code(rig.controller->get_grant(kIncarnation, "audio", before)), ErrorCode::ipc_peer_unauthorized);
    EXPECT_EQ(code(rig.controller->get_grant(kIncarnation, "wifi", wifi)), ErrorCode::ipc_peer_unauthorized);
    EXPECT_EQ(code(rig.confirm(before, session)), ErrorCode::ipc_peer_unauthorized);
    EXPECT_EQ(code(rig.controller->revoke_resource(kIncarnation, "audio", grant, 1, "user")), ErrorCode::ipc_peer_unauthorized);
    audiod.settle_all();
    audiod.close();
    EXPECT_TRUE(rig.confirm(grant, session));
    EXPECT_TRUE(rig.until([&] { return rig.state() == "idle"; }));
    EXPECT_TRUE(rig.confirm(grant, session));
    const auto totals = rig.totals(grant); // the final counts too
    EXPECT_EQ(totals.at("state"), "released");
    EXPECT_EQ(totals.at("media.output_cancel"), "2048");
}

TEST(AudioBus, WhatWasRetiredProperlyIsNotLeftBehind) {
    for (const bool crash : {false, true}) {
        Rig rig;
        const auto grant = rig.grant();
        const auto session = rig.begin();
        auto audiod = rig.attached(grant, session);
        EXPECT_TRUE(rig.revoke(grant));
        audiod.close();
        EXPECT_TRUE(rig.confirm(grant, session));
        EXPECT_TRUE(rig.until([&] { return rig.totals(grant).at("state") == "released"; }));
        if (!crash) { EXPECT_TRUE(rig.controller->unregister_consumer()); }
        rig.controller.reset();
        EXPECT_TRUE(rig.until([&] { const std::scoped_lock held{rig.lock}; return rig.bus->service().registered_consumer().value == 0; }));
        rig.connect();
        EXPECT_EQ(code(rig.controller->get_grant(kIncarnation, "audio", grant)), ErrorCode::ipc_peer_unauthorized);
        EXPECT_EQ(code(rig.confirm(grant, session)), ErrorCode::ipc_peer_unauthorized);
    }
}

// The controller may know of audiod's end before AA has read it.
TEST(AudioBus, ConfirmRightAfterTheClose) {
    Rig rig;
    const auto grant = rig.grant();
    const auto session = rig.begin();
    auto audiod = rig.attached(grant, session);
    EXPECT_TRUE(rig.say(kMedia, 2048));
    EXPECT_TRUE(rig.until([&] { audiod.read(); return audiod.heard[kMedia].size() == 2048 * 4; }));
    {
        const std::scoped_lock held{rig.lock}; // no poll between these
        for (std::uint64_t frame = 1; frame <= 150; ++frame) EXPECT_TRUE(audiod.report(1, frame));
        audiod.close();
        auto& service = rig.bus->service();
        EXPECT_TRUE(rig.audio.confirm_retired(service.registered_consumer(), kIncarnation, grant, session, "cancelled", rig.now()));
    }
    EXPECT_EQ(rig.signal("AudioStateChanged", "eof").grant_number, grant);
    EXPECT_TRUE(rig.revoke(grant));
    EXPECT_TRUE(rig.until([&] { return rig.state() == "idle"; }));
    EXPECT_EQ(rig.totals(grant).at("media.presented"), "150");

    // And before ATTACH was read, or with a bad record in the way.
    for (const bool bad : {false, true}) {
        const auto next = rig.grant();
        auto other = bad ? rig.attached(next, session) : rig.open(next, session);
        {
            const std::scoped_lock held{rig.lock};
            if (bad) { EXPECT_TRUE(other.garbage()); }
            other.close();
            EXPECT_TRUE(rig.audio.confirm_retired(rig.bus->service().registered_consumer(), kIncarnation, next, session, "cancelled", rig.now()));
        }
        // The bus daemon may hold its copy of a new descriptor a moment longer, and AA sees the end only then.
        EXPECT_TRUE(rig.until([&] { return rig.state() == (bad ? "active" : "granted"); }));
        EXPECT_TRUE(rig.revoke(next));
        EXPECT_TRUE(rig.until([&] { return rig.state() == "idle"; }));
    }
}

// A proof and sound that no poll has seen yet.
TEST(AudioBus, ARevokeBetweenPolls) {
    Rig rig;
    const auto grant = rig.grant();
    const auto session = rig.begin();
    auto audiod = rig.attached(grant, session);
    rig.hang_up();
    audiod.close();
    EXPECT_GT(rig.begin(), session);
    EXPECT_TRUE(rig.say(kMedia, 1024));
    {
        const std::scoped_lock held{rig.lock};
        const aa::core::ConsumerId owner{rig.registration};
        EXPECT_TRUE(rig.audio.confirm_retired(owner, kIncarnation, grant, session, "cancelled", rig.now()));
        EXPECT_TRUE(rig.bus->service().resource_grants()->revoke_resource(owner, kIncarnation, "audio", grant, 5000, "user", rig.now()));
    }
    EXPECT_EQ(rig.totals(grant).at("media.aa_cancel"), "1024");
    EXPECT_EQ(rig.resources().at("audio.ungranted.media"), "0");
}

TEST(AudioBus, AClientWithoutDescriptorsIsRefusedAtOnce) {
    Rig rig;
    rig.controller.reset();
    EXPECT_TRUE(rig.until([&] { const std::scoped_lock held{rig.lock}; return rig.bus->service().registered_consumer().value == 0; }));
    rig.controller.emplace(ControlBusClient::connect(ControlBusClient::Signals::subscribe).value());
    ASSERT_TRUE(rig.controller->register_consumer(BusName{"org.custom.AudioTest"}));
    rig.resume();
    const auto grant = rig.grant();
    const auto session = rig.begin();
    const auto began = Clock::now();
    EXPECT_EQ(code(rig.controller->open_audio(kIncarnation, grant, session, 3, kPayload)), ErrorCode::channel_unsupported_capability);
    EXPECT_LT(Clock::now() - began, 500ms);
    EXPECT_EQ(rig.state(), "granted"); // no attempt was made
    EXPECT_EQ(rig.signal("AudioStateChanged").reason, "session_started");
    EXPECT_FALSE(rig.controller->wait_signal(aa::core::Milliseconds{50}));
}

TEST(AudioBus, Focus) {
    using Told = std::vector<std::pair<std::uint32_t, bool>>;
    Rig rig;
    auto& bus = *rig.controller;
    const auto session = rig.begin();
    rig.ask(1); // no grant
    EXPECT_EQ(rig.signal("AudioFocusRequested").grant_number, 0U);
    EXPECT_EQ(rig.told(), (Told{{5, false}}));

    const auto grant = rig.grant();
    EXPECT_TRUE(bus.set_audio_focus(kIncarnation, grant, session, 1)); // a grant that came later
    EXPECT_EQ(rig.told(), (Told{{1, true}}));
    rig.ask(1);
    auto request = rig.signal("AudioFocusRequested");
    EXPECT_EQ(request.focus_type, 1U);
    EXPECT_EQ(request.grant_number, grant);
    EXPECT_EQ(request.session, session);
    const auto reply = [&](std::uint64_t incarnation, std::uint64_t registration, std::uint64_t of_session,
                           std::uint64_t of_grant, std::uint64_t id, std::uint32_t state) {
        return code(bus.reply_audio_focus(incarnation, registration, of_session, of_grant, id, state));
    };
    const auto id = request.focus_request;
    const auto me = rig.registration;
    constexpr auto stale = ErrorCode::ipc_stale_state;
    EXPECT_EQ(reply(1, me, session, grant, id, 1), ErrorCode::ipc_stale_incarnation);
    EXPECT_EQ(reply(kIncarnation, me + 1, session, grant, id, 1), stale);
    EXPECT_EQ(reply(kIncarnation, me, session + 1, grant, id, 1), stale);
    EXPECT_EQ(reply(kIncarnation, me, session, grant + 1, id, 1), stale);
    EXPECT_EQ(reply(kIncarnation, me, session, grant, id + 1, 1), stale);
    for (const std::uint32_t state : {0U, 8U}) EXPECT_EQ(reply(kIncarnation, me, session, grant, id, state), ErrorCode::ipc_malformed_request);
    EXPECT_TRUE(rig.told().empty());
    EXPECT_EQ(reply(kIncarnation, me, session, grant, id, 2), ErrorCode{});
    EXPECT_EQ(rig.told(), (Told{{2, false}}));
    EXPECT_EQ(reply(kIncarnation, me, session, grant, id, 2), stale); // once

    rig.ask(2); // replaced by the next one
    const auto older = rig.signal("AudioFocusRequested").focus_request;
    rig.ask(3);
    const auto newer = rig.signal("AudioFocusRequested").focus_request;
    EXPECT_EQ(reply(kIncarnation, me, session, grant, older, 1), stale);
    EXPECT_TRUE(bus.set_audio_focus(kIncarnation, grant, session, 5)); // closes it
    EXPECT_EQ(reply(kIncarnation, me, session, grant, newer, 1), stale);
    EXPECT_EQ(rig.told(), (Told{{5, true}}));

    rig.ask(4); // release needs no one
    EXPECT_EQ(rig.signal("AudioFocusRequested").focus_type, 4U);
    EXPECT_EQ(rig.told(), (Told{{3, false}}));

    rig.ask(1);
    const auto late = rig.signal("AudioFocusRequested").focus_request;
    rig.skip(2001ms);
    EXPECT_TRUE(rig.until([&] { const std::scoped_lock held{rig.lock}; return !rig.focus.empty(); }));
    EXPECT_EQ(rig.told(), (Told{{5, false}}));
    EXPECT_EQ(reply(kIncarnation, me, session, grant, late, 1), stale);
    const auto totals = rig.totals(grant);
    EXPECT_EQ(totals.at("focus.requests"), "5");
    EXPECT_EQ(totals.at("focus.replies"), "1");
    EXPECT_EQ(totals.at("focus.set"), "2");
    EXPECT_EQ(totals.at("focus.timeouts"), "1");

    EXPECT_EQ(code(bus.set_audio_focus(1, grant, session, 1)), ErrorCode::ipc_stale_incarnation);
    EXPECT_EQ(code(bus.set_audio_focus(kIncarnation, grant, session, 9)), ErrorCode::ipc_malformed_request);
    EXPECT_EQ(code(bus.set_audio_focus(kIncarnation, grant, session + 1, 1)), stale);
    rig.ask(1); // a revoke voids it, and a late gain can't undo the loss
    const auto open = rig.signal("AudioFocusRequested").focus_request;
    EXPECT_TRUE(rig.revoke(grant));
    EXPECT_EQ(rig.told(), (Told{{5, true}}));
    EXPECT_EQ(reply(kIncarnation, me, session, grant, open, 1), stale);
    EXPECT_EQ(code(bus.set_audio_focus(kIncarnation, grant, session, 1)), stale);
    EXPECT_TRUE(rig.told().empty());
}

// An A26 repeats a gain that has no answer every 0.5 s (§8).
TEST(AudioBus, ARepeatedFocusRequestIsTheSameOne) {
    using Told = std::vector<std::pair<std::uint32_t, bool>>;
    Rig rig;
    const auto session = rig.begin();
    const auto grant = rig.grant();
    const auto repeat = [&](int times) {
        for (; times > 0; --times) {
            rig.skip(500ms);
            rig.ask(1);
        }
        rig.settle();
    };
    rig.ask(1);
    const auto id = rig.signal("AudioFocusRequested").focus_request;
    repeat(2); // the controller needs a second
    EXPECT_TRUE(rig.told().empty());
    EXPECT_TRUE(rig.controller->reply_audio_focus(kIncarnation, rig.registration, session, grant, id, 1));
    EXPECT_EQ(rig.told(), (Told{{1, false}}));

    rig.ask(1); // a new one, since the last was answered
    EXPECT_EQ(rig.signal("AudioFocusRequested").focus_request, id + 1);
    repeat(3);
    EXPECT_TRUE(rig.told().empty());
    rig.skip(500ms); // 2 s after the first time it asked
    EXPECT_TRUE(rig.until([&] { const std::scoped_lock held{rig.lock}; return !rig.focus.empty(); }));
    EXPECT_EQ(rig.told(), (Told{{5, false}}));

    rig.ask(1);
    rig.ask(2); // another type is another request
    EXPECT_EQ(rig.signal("AudioFocusRequested").focus_request, id + 2);
    EXPECT_EQ(rig.signal("AudioFocusRequested").focus_request, id + 3);
    rig.ask(2);
    rig.ask(4);
    EXPECT_EQ(rig.signal("AudioFocusRequested").focus_type, 4U);
    EXPECT_EQ(rig.told(), (Told{{3, false}}));
    const auto totals = rig.totals(grant);
    EXPECT_EQ(totals.at("focus.requests"), "5"); // as many as there were signals
    EXPECT_EQ(totals.at("focus.timeouts"), "1");
}

// 3 stops the phone's player until someone presses play, 5 until a gain (§8).
TEST(AudioBus, ARevokeOnlyPausesUnlessThePhoneWasStopped) {
    using Told = std::vector<std::pair<std::uint32_t, bool>>;
    Rig rig;
    auto session = rig.begin();
    for (const auto& [last, revoked] : {std::pair{1U, 5U}, {3U, 3U}, {4U, 5U}, {5U, 5U}}) {
        const auto grant = rig.grant();
        EXPECT_TRUE(rig.controller->set_audio_focus(kIncarnation, grant, session, last));
        EXPECT_TRUE(rig.revoke(grant));
        EXPECT_EQ(rig.told(), (Told{{last, true}, {revoked, true}}));
    }
    // It is the phone's state, and a new phone session has none.
    auto grant = rig.grant();
    EXPECT_TRUE(rig.controller->set_audio_focus(kIncarnation, grant, session, 3));
    rig.hang_up();
    session = rig.begin();
    (void)rig.told();
    EXPECT_TRUE(rig.revoke(grant));
    EXPECT_EQ(rig.told(), (Told{{5, true}}));
}

TEST(AudioBus, ClockJumpsSplitStreams) {
    Rig rig;
    const auto grant = rig.grant();
    auto audiod = rig.attached(grant, rig.begin());
    const auto at = [&](Byte role, std::uint64_t us) { EXPECT_TRUE(rig.say(role, 1600, us)); };
    at(kGuidance, 5'000'000); // 100 ms each
    at(kSystem, 5'000'000);
    at(kGuidance, 5'100'000);
    at(kGuidance, 5'300'000); // 100 ms missing
    at(kGuidance, 1'000'000); // the clock went back
    EXPECT_TRUE(rig.until([&] { audiod.read(); return audiod.streams.size() == 4; }));
    std::vector<std::uint32_t> ends;
    for (const auto& [id, stream] : audiod.streams) ends.push_back(stream.end);
    EXPECT_EQ(ends, (std::vector<std::uint32_t>{5, 4, 4, 0}));
    EXPECT_EQ(audiod.streams.rbegin()->second.epoch, 2U);
    const auto totals = rig.totals(grant);
    EXPECT_EQ(totals.at("guidance.suspected"), "1");
    EXPECT_EQ(totals.at("guidance.suspected_ms"), "100");
}

// A stream can begin without a stamp. Only what runs on may keep its time.
TEST(AudioBus, NoStampAfterDroppedSound) {
    Rig rig;
    auto grant = rig.grant();
    const auto session = rig.begin();
    auto audiod = rig.attached(grant, session);
    for (int i = 0; i < 21; ++i) EXPECT_TRUE(rig.say(kMedia, 4800)); // one too many
    EXPECT_TRUE(rig.until([&] { audiod.read(); return audiod.streams.size() == 1 && audiod.streams.begin()->second.end == 6; }));
    audiod.present_all();
    audiod.settle_all();
    EXPECT_TRUE(rig.until([&] { return number(rig.totals(grant), "media.held") == 0; }));
    EXPECT_TRUE(rig.say(kMedia, 2048, 0));
    EXPECT_TRUE(rig.say(kGuidance, 1024));
    EXPECT_TRUE(rig.until([&] { audiod.read(); return audiod.streams.size() == 3 && audiod.heard[kGuidance].size() == 2048; }));
    EXPECT_EQ(std::next(audiod.streams.begin())->second.epoch, 0U);
    EXPECT_EQ(audiod.streams.rbegin()->second.epoch, 1U);

    EXPECT_TRUE(rig.revoke(grant));
    EXPECT_TRUE(rig.say(kMedia, 2048)); // ungranted
    EXPECT_TRUE(rig.until([&] { audiod.read(); return audiod.eof; }));
    audiod.settle_all();
    audiod.close();
    EXPECT_TRUE(rig.confirm(grant, session));
    EXPECT_TRUE(rig.until([&] { return rig.state() == "idle"; }));
    grant = rig.grant();
    auto next = rig.attached(grant, session);
    for (const Byte role : {kMedia, kGuidance, kSystem}) EXPECT_TRUE(rig.say(role, 1024, 0));
    EXPECT_TRUE(rig.until([&] { next.read(); return next.streams.size() == 3 && next.heard[kSystem].size() == 2048; }));
    for (const auto& [id, stream] : next.streams) EXPECT_EQ(stream.epoch, 0U) << id;
    EXPECT_EQ(rig.state(), "active");
}

TEST(AudioBus, AClockJumpInDroppedSoundEndsTheStreamOnce) {
    for (const std::uint64_t us : {std::uint64_t{1'000'000}, std::uint64_t{90'000'000}}) {
        Rig rig;
        const auto grant = rig.grant();
        auto audiod = rig.attached(grant, rig.begin());
        EXPECT_TRUE(rig.say(kSystem, 320, 50'000'000));
        for (std::uint64_t i = 0; i < 20; ++i) EXPECT_TRUE(rig.say(kMedia, 4800, 50'000'000 + i * 100'000));
        EXPECT_TRUE(rig.say(kMedia, 4800, us)); // no room
        EXPECT_TRUE(rig.say(kMedia, 4800, us + 500'000));
        EXPECT_TRUE(rig.until([&] { audiod.read(); return audiod.streams.size() == 2 && audiod.streams.rbegin()->second.end != 0; }));
        EXPECT_EQ(audiod.streams.rbegin()->second.end, 6U);
        EXPECT_EQ(audiod.streams.begin()->second.end, 0U); // it has seen no jump
        const auto totals = rig.totals(grant);
        EXPECT_EQ(totals.at("media.suspected"), "0");
        EXPECT_EQ(totals.at("media.overflow"), "9600");
        // The other role finds the jump in its own sound.
        EXPECT_TRUE(rig.say(kSystem, 320, us + 600'000));
        EXPECT_TRUE(rig.until([&] { audiod.read(); return audiod.streams.size() == 3; }));
        EXPECT_EQ(audiod.streams.begin()->second.end, us < 50'000'000 ? 4U : 5U);
        EXPECT_EQ(audiod.streams.rbegin()->second.epoch, us < 50'000'000 ? 2U : 1U);
    }
}

TEST(AudioBus, ManyPromptsStayReadable) {
    Rig rig;
    const auto grant = rig.grant();
    auto audiod = rig.attached(grant, rig.begin());
    // 200 short prompts a role that nobody settles: 64 open, the rest queued.
    for (int i = 0; i < 200; ++i)
        for (const Byte role : {kMedia, kGuidance, kSystem}) {
            EXPECT_TRUE(rig.say(role, 16));
            rig.stop_channel(role);
        }
    // Each of them to its END: settling a stream before that is a protocol fault.
    EXPECT_TRUE(rig.until([&] {
        audiod.read();
        return audiod.streams.size() == 3 * 64 &&
               std::ranges::all_of(audiod.streams, [](const auto& entry) { return entry.second.end != 0; });
    }));
    const auto totals = rig.totals(grant); // one D-Bus message
    std::uint64_t listed = 0;
    for (const auto& [key, value] : totals) listed += key.starts_with("stream.") ? 1U : 0U;
    EXPECT_EQ(listed + number(totals, "streams.omitted"), 600U);
    EXPECT_GT(listed, 100U);
    audiod.present_all();
    audiod.settle_all();
    EXPECT_TRUE(rig.until([&] { audiod.read(); return audiod.streams.size() == 6 * 64; }));
}

TEST(AudioBus, TheLast64GrantsStayReadable) {
    Rig rig;
    for (int i = 0; i < 66; ++i) {
        EXPECT_TRUE(rig.revoke(rig.grant()));
        const auto wifi = rig.controller->grant_resource(kIncarnation, "wifi", 0, 0, {}); // has its own history
        EXPECT_TRUE(rig.controller->revoke_resource(kIncarnation, "wifi", wifi.value(), 1000, "user"));
    }
    EXPECT_EQ(code(rig.controller->get_grant(kIncarnation, "audio", 2)), ErrorCode::ipc_malformed_request);
    EXPECT_EQ(rig.totals(3).at("media.submitted"), "0");
}

TEST(AudioBus, WhatThePhoneMayNotSend) {
    Rig rig;
    rig.grant();
    const auto session = rig.begin();
    EXPECT_FALSE(rig.say(kMedia, 0));
    EXPECT_FALSE(rig.say(kMedia, 4801));
    EXPECT_FALSE(rig.say(kSystem, 3201));
    EXPECT_TRUE(rig.say(kMedia, 4800));
    const std::scoped_lock held{rig.lock};
    const std::array<Byte, 8> two_frames{};
    for (const Byte role : {Byte{0}, Byte{4}}) {
        EXPECT_FALSE(rig.audio.deliver(session, role, 0, two_frames, rig.now()));
    }
    const std::array<Byte, 3> partial{};
    EXPECT_FALSE(rig.audio.deliver(session, kMedia, 0, partial, rig.now()));
    // An old session's sound is counted.
    EXPECT_TRUE(rig.audio.deliver(session + 1, kMedia, 0, two_frames, rig.now()));
    std::map<std::string, std::string> counts;
    rig.audio.describe_resources(counts);
    EXPECT_EQ(counts.at("audio.ungranted.media"), "2");
}

// The reference `audiod` of PR 1 in its own process, played out and killed.
TEST(AudioBus, ReferenceConsumerProcess) {
    for (const bool killed : {false, true}) {
        Rig rig;
        const auto grant = rig.grant();
        const auto session = rig.begin();
        auto endpoint = rig.controller->open_audio(kIncarnation, grant, session, 3, kPayload);
        ASSERT_TRUE(endpoint);
        const std::array<std::string, 7> args{AA_AUDIO_CONSUMER_PATH, std::to_string(endpoint.value().fd.get()),
            std::to_string(kIncarnation), std::to_string(grant), std::to_string(session), std::to_string(kPayload), "60"};
        const auto child = ::fork();
        ASSERT_GE(child, 0);
        if (child == 0) {
            (void)::fcntl(endpoint.value().fd.get(), F_SETFD, 0);
            ::execl(args[0].c_str(), args[0].c_str(), args[1].c_str(), args[2].c_str(), args[3].c_str(),
                    args[4].c_str(), args[5].c_str(), args[6].c_str(), nullptr);
            ::_exit(127);
        }
        endpoint = aa::Error{ErrorCode::transport_closed}; // our copy
        EXPECT_TRUE(rig.until([&] { return rig.state() == "active"; }));
        for (int i = 0; i < 10; ++i) EXPECT_TRUE(rig.say(kMedia, 2048));
        EXPECT_TRUE(rig.say(kGuidance, 1024));
        rig.stop_channel(kGuidance);
        if (killed) {
            EXPECT_TRUE(rig.until([&] { return number(rig.totals(grant), "media.presented") > 0; }));
            ::kill(child, SIGKILL);
            EXPECT_TRUE(rig.until([&] { return rig.resources().at("audio.stream_state") == "eof"; }));
        } else {
            EXPECT_TRUE(rig.until([&] { return number(rig.totals(grant), "media.presented") == 10 * 2048; }));
        }
        EXPECT_TRUE(rig.revoke(grant));
        int status{};
        EXPECT_EQ(::waitpid(child, &status, 0), child);
        EXPECT_EQ(WIFEXITED(status) && WEXITSTATUS(status) == 0, !killed);
        EXPECT_TRUE(rig.confirm(grant, session, killed ? "cancelled" : "drained"));
        EXPECT_TRUE(rig.until([&] { return rig.state() == "idle"; }));
        const auto totals = rig.totals(grant);
        expect_settled(totals, "media", 10 * 2048);
        expect_settled(totals, "guidance", 1024);
        if (killed) { EXPECT_GT(number(totals, "media.unreported"), 0U); }
        else { EXPECT_EQ(number(totals, "media.presented"), 10U * 2048); }
        if (!killed) {
            EXPECT_GE(number(totals, "media.latency_max_ms"), 60U);
            EXPECT_LT(number(totals, "media.latency_max_ms"), 1000U);
        }
    }
}

} // namespace
