// SPDX-License-Identifier: GPL-3.0-or-later
// The packaged supervisor loop (#221, #240 review P3-7) driven through its
// ports: a real ControlService, fake wired worker, fake wireless run and a
// scripted USB scan.
#include "../../src/audio/AudioSinkFactory.hpp"
#include "../../tools/wired-receiver/VideoOutlet.hpp"
#include "../../tools/wireless-receiver/ManagedVideo.hpp"
#include "../../tools/wireless-receiver/Supervisor.hpp"
#include "../../tools/wireless-receiver/WorkerStatus.hpp"
#include "../../tools/wireless-receiver/WirelessStartup.hpp"
#include "../dbus/fakes.hpp"

#include <aa/audio/AudioRenderWorker.hpp>
#include <aa/config/ContentMargins.hpp>
#include <aa/config/VideoProfiles.hpp>
#include <aa/ipc/DisplaySettings.hpp>
#include <aa/ipc/LiveApply.hpp>
#include <aa/ipc/VideoSettings.hpp>
#include <aa/ipc/VideoChannel.hpp>
#include <gtest/gtest.h>

#include <atomic>
#include <climits>
#include <condition_variable>
#include <deque>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <filesystem>
#include <mutex>
#include <poll.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>

namespace {

namespace wr = aa::wireless_receiver;
namespace ipc = aa::ipc;
using aa::ErrorCode;
using namespace std::chrono_literals;

constexpr std::uint32_t kUid = 1000;

const aa::trust::WiredIdentity kWiredIdentity{
    "18d1", "4ee1", "wired-serial", "Android", "Android Auto", "wired-accessory", "1-1"};
const aa::trust::TransportIdentity kWirelessA{
    aa::trust::WirelessIdentity{"12:34:56:78:9A:BC", "12:34:56:78:9A:BD"}};
const aa::trust::TransportIdentity kWirelessB{
    aa::trust::WirelessIdentity{"12:34:56:78:9A:BE", "12:34:56:78:9A:BD"}};

wr::ArbitrationPolicy fast_policy() {
    wr::ArbitrationPolicy policy;
    policy.healthy_run = 300ms;
    policy.first_backoff = 10ms;
    policy.max_backoff = 40ms;
    policy.wired_attempts = 3;
    policy.absent_reset = 60ms;
    policy.scan_interval = 0ms;
    return policy;
}

struct Harness final {
    ipc::test::FakePeerCredentials credentials{};
    ipc::test::RecordingEventSink events{};
    ipc::test::SequencePairingIds ids{};
    ipc::test::RecordingPhoneDirectory phones{};
    ipc::ProjectionPolicy policy{};
    ipc::ControlService service;
    const ipc::BusName owner{":1.40"};
    const ipc::BusName name{"org.custom.Consumer"};

    std::vector<aa::trust::ApprovedPhone> approved{};
    std::vector<wr::WiredCandidate> attached{};
    bool worker_running{};
    unsigned worker_starts{};
    unsigned worker_stops{};
    unsigned idr_requests{};
    unsigned keyframes{};
    // A stopped worker stays unreaped until the test clears worker_exiting (#520).
    bool worker_lingers{};
    bool worker_exiting{};
    unsigned usb_scans{};
    unsigned cycles{};
    bool spawn_fails{};
    unsigned wireless_runs{};
    unsigned releases{};
    unsigned video_accepts{};
    unsigned video_releases{};
    bool process_running{true};
    bool wireless_idle{true};
    bool video_blocked{};
    unsigned video_gate_checks{};
    std::vector<std::string> reports{};
    wr::Supervisor::Clock::time_point fake_now{100s};
    bool use_fake_clock{false};
    // The wireless run: returns its status after `keep` says stop, or at once.
    std::function<int(const wr::WirelessKeep&)> wireless = [](const wr::WirelessKeep&) { return 0; };
    // Bus calls dispatched in a turn, and what the wired worker reported.
    std::function<void()> on_cycle{};
    std::function<bool()> on_worker_status{};
    std::function<void()> on_service_video{};
    std::function<void()> on_worker_start{};

    wr::Supervisor supervisor;

    std::optional<aa::trust::TransportIdentity> named{};
    explicit Harness(wr::ArbitrationPolicy arbitration = fast_policy(), bool fake_clock = false,
                     ipc::ResourceModePolicy mode = {})
        : service({kUid, mode.mode == ipc::ResourceMode::managed, mode, 42}, {credentials, events, ids, phones, nullptr, {},
                                          [this] { return worker_running; }, &policy}),
          use_fake_clock(fake_clock),
          supervisor(wr::SupervisorPorts{
              [this](aa::core::Milliseconds) -> aa::core::Result<void> {
                  ++cycles;
                  if (on_cycle) on_cycle();
                  return {};
              },
              [this]() -> ipc::ControlService& { return service; },
              policy,
              [this]() -> const std::vector<aa::trust::ApprovedPhone>& { return approved; },
              [this](const std::optional<wr::WiredCandidate>&) {
                  ++usb_scans;
                  return attached;
              },
              [this](const wr::WiredCandidate&) {
                  EXPECT_FALSE(worker_exiting) << "second USB worker before the first is gone";
                  if (spawn_fails) return false;
                  if (on_worker_start) on_worker_start();
                  ++worker_starts;
                  worker_running = true;
                  return true;
              },
              [this] { return worker_running; },
              [this] {
                  if (worker_running) {
                      ++worker_stops;
                      worker_exiting = worker_lingers;
                  }
                  worker_running = false;
              },
              [this] { ++idr_requests; },
              [this](const wr::WirelessKeep& keep, const std::optional<aa::trust::TransportIdentity>& target) {
                  named = target;
                  ++wireless_runs;
                  return wireless(keep);
              },
              [this] { return wireless_idle; },
              [this] { ++releases; },
              [this] { return process_running; },
              [this](const char* what, ErrorCode) { reports.emplace_back(what); },
              [this] { return use_fake_clock ? fake_now : wr::Supervisor::Clock::now(); },
              [this] {
                  ++video_accepts;
                  if (on_service_video) on_service_video();
              },
              [this] { ++video_releases; },
              {},
              [this] {
                  ++video_gate_checks;
                  return video_blocked;
              },
              [this] { ++keyframes; },
              [this] { return on_worker_status ? on_worker_status() : true; },
              {}, {}, {}, {}, {},
              [this] { return worker_exiting; },
          }, arbitration) {
        credentials.add_connection(owner, kUid);
        credentials.set_owner(name, owner);
        policy.check_ready = [] { return aa::core::Result<void>{}; };
    }
    aa::core::ConsumerId start() {
        const auto registered = service.register_consumer(owner, name);
        EXPECT_TRUE(registered);
        EXPECT_TRUE(service.set_projection_mode(owner, "projection_ready"));
        EXPECT_TRUE(service.start_projection(owner));
        return registered ? registered.value() : aa::core::ConsumerId{};
    }
    void step(unsigned turns = 1) {
        for (unsigned i = 0; i < turns; ++i) {
            EXPECT_FALSE(supervisor.step(aa::core::Milliseconds{0}).has_value());
        }
    }
    void approve_wired(std::uint64_t id = 7) {
        approved.push_back({{id}, kWiredIdentity, aa::trust::IdentityStrength::serial_backed});
    }
    void attach(std::uint64_t id = 7) { attached = {{{id}, "1-2"}}; }
    void approve_wireless(std::uint64_t id, const aa::trust::TransportIdentity& identity) {
        approved.push_back({{id}, identity, aa::trust::IdentityStrength::serial_backed});
    }
    bool step_until(const std::function<bool()>& done, std::chrono::milliseconds limit = 2s) {
        const auto until = std::chrono::steady_clock::now() + limit;
        while (!done()) {
            if (std::chrono::steady_clock::now() >= until) return false;
            step();
            std::this_thread::sleep_for(1ms);
        }
        return true;
    }
};

void prepare_managed(Harness& h) {
    h.approve_wired();
    h.approve_wireless(8, kWirelessA);
    h.approve_wireless(9, kWirelessB);
    h.phones.listed_phones = std::vector<std::map<std::string, std::string>>{
        {{"phone_id", "7"}, {"transport", "wired"}, {"label", "private"}},
        {{"phone_id", "8"}, {"transport", "wireless"}},
        {{"phone_id", "9"}, {"transport", "wireless"}}};
    ASSERT_TRUE(h.service.register_consumer(h.owner, h.name));
    auto& grants = *h.service.resource_grants();
    for (const auto kind : ipc::kAllResources) {
        ASSERT_TRUE(grants.report_baseline_clean(*grants.pending_retire_fence(kind)));
    }
    ASSERT_TRUE(h.service.resume_grants(h.owner, 42, 1));
    ASSERT_TRUE(h.service.grant_resource(h.owner, 42, "wifi", 0, 0, {}));
    ASSERT_TRUE(h.service.grant_resource(h.owner, 42, "bluetooth", 0, 0, {}));
}

TEST(ManagedSupervisor, ManagedStartInitializesAndReplacesVideoProjection) {
    Harness h{fast_policy(), true, {ipc::ResourceMode::managed, "org.custom.Consumer"}};
    prepare_managed(h);
    ipc::VideoSettings video({}, aa::config::default_video_profiles(), false);
    h.policy.video = &video;
    ASSERT_TRUE(h.service.start_session(h.owner, 42, "wired", {7}));
    const auto first = h.service.video_settings(h.owner);
    ASSERT_TRUE(first);
    EXPECT_EQ(first.value().at("projection"), "1");
    EXPECT_EQ(first.value().at("projection.path"), "automatic");
    EXPECT_EQ(first.value().at("planned.path"), "software");
    ASSERT_TRUE(h.service.report_video_path(h.owner, 1, "software", "", false));
    const auto attempt = video.path_attempt();
    video.switch_path_now(false);
    EXPECT_EQ(video.path_attempt(), attempt + 1);

    ASSERT_TRUE(h.service.start_session(h.owner, 42, "wireless", {8}));
    const auto second = h.service.video_settings(h.owner);
    ASSERT_TRUE(second);
    EXPECT_EQ(second.value().at("projection"), "2");
    EXPECT_EQ(second.value().at("planned.path"), "software");
    EXPECT_FALSE(h.service.report_video_path(h.owner, 1, "software", "", false));
    EXPECT_TRUE(h.service.report_video_path(h.owner, 2, "software", "", false));
}

TEST(ManagedSupervisor, ManagedWirelessPropagatesFatalExitAfterRetiringSelection) {
    Harness h{fast_policy(), true, {ipc::ResourceMode::managed, "org.custom.Consumer"}};
    prepare_managed(h);
    ASSERT_TRUE(h.service.start_session(h.owner, 42, "wireless", {8}));
    h.wireless = [&](const wr::WirelessKeep& keep) {
        EXPECT_TRUE(keep(h.service.state(), kWirelessA));
        h.process_running = false;
        return 1;
    };
    EXPECT_EQ(h.supervisor.step(aa::core::Milliseconds{0}), 1);
    EXPECT_FALSE(h.service.selected_session());
    EXPECT_FALSE(h.policy.active_transport);
    const auto phones = h.service.list_attached_phones(h.owner);
    EXPECT_TRUE(phones && phones.value().empty());
}

TEST(ManagedSupervisor, KnownUsbDuringNamedWirelessWaitOnlyChangesAttachedPhones) {
    Harness h{fast_policy(), true, {ipc::ResourceMode::managed, "org.custom.Consumer"}};
    prepare_managed(h);
    h.step();
    EXPECT_EQ(h.wireless_runs, 0U);
    ASSERT_TRUE(h.service.start_session(h.owner, 42, "wireless", {9}));
    h.wireless = [&](const wr::WirelessKeep& keep) {
        EXPECT_TRUE(h.named && aa::trust::identity_key(*h.named) == aa::trust::identity_key(kWirelessB));
        h.attach();
        h.attached.push_back({{7}, "1-3"});
        h.attached.push_back({{99}, "1-4"});
        EXPECT_TRUE(keep(h.service.state(), std::nullopt));
        EXPECT_TRUE(keep(h.service.state(), std::nullopt));
        const auto listed = h.service.list_attached_phones(h.owner);
        const std::vector<std::map<std::string, std::string>> expected{
            {{"phone_id", "7"}, {"transport", "wired"}}};
        EXPECT_TRUE(listed && listed.value() == expected);
        EXPECT_EQ(std::count_if(h.events.events.begin(), h.events.events.end(), [](const auto& event) {
            return std::holds_alternative<ipc::PhonesChanged>(event);
        }), 1);
        EXPECT_TRUE(keep(h.service.state(), kWirelessB));
        const auto both = h.service.list_attached_phones(h.owner);
        EXPECT_TRUE(both && both.value().size() == 2);
        EXPECT_TRUE(keep(h.service.state(), std::nullopt));
        const auto detached = h.service.list_attached_phones(h.owner);
        EXPECT_TRUE(detached && detached.value() == expected);
        EXPECT_EQ(h.worker_starts, 0U);
        EXPECT_TRUE(h.service.start_session(h.owner, 42, "wired", {7}));
        EXPECT_FALSE(keep(h.service.state(), kWirelessB));
        return 0;
    };
    h.step();
    EXPECT_EQ(h.worker_starts, 0U);
    h.step();
    EXPECT_EQ(h.worker_starts, 1U);
    EXPECT_EQ(h.wireless_runs, 1U);
    ASSERT_TRUE(h.service.start_session(h.owner, 42, "wired", {}));
    h.step(3);
    EXPECT_FALSE(h.worker_running);
    EXPECT_EQ(h.worker_starts, 1U);
    h.attached.clear();
    h.step();
    const auto empty = h.service.list_attached_phones(h.owner);
    EXPECT_TRUE(empty && empty.value().empty());
}

TEST(ManagedSupervisor, ReplacementWaitsForWifiRetirementProof) {
    Harness h{fast_policy(), true, {ipc::ResourceMode::managed, "org.custom.Consumer"}};
    prepare_managed(h);
    ASSERT_TRUE(h.service.start_session(h.owner, 42, "wireless", {8}));
    auto& grants = *h.service.resource_grants();
    std::optional<ipc::OperationFence> retirement;
    h.wireless = [&](const wr::WirelessKeep& keep) {
        const auto use = grants.begin_acquire(ipc::ResourceKind::wifi, std::chrono::steady_clock::now());
        EXPECT_TRUE(use);
        if (!use) return 1;
        EXPECT_TRUE(grants.confirm_acquired(use.value(), std::chrono::steady_clock::now()));
        EXPECT_TRUE(h.service.start_session(h.owner, 42, "wireless", {9}));
        EXPECT_FALSE(keep(h.service.state(), kWirelessA));
        const auto closing = grants.end_use(use.value(), std::chrono::steady_clock::now());
        if (closing) retirement = closing.value();
        return 0;
    };
    h.step(3);
    ASSERT_TRUE(retirement);
    EXPECT_EQ(h.wireless_runs, 1U);
    h.wireless = [](const wr::WirelessKeep&) { return 0; };
    ASSERT_TRUE(grants.report_proof(*retirement, true, {}, std::chrono::steady_clock::now()));
    h.step();
    EXPECT_EQ(h.wireless_runs, 2U);
    EXPECT_EQ(h.named, kWirelessB);
}

TEST(ManagedSupervisor, SleepWaitsForWiredWorkerAndAbortNeverRestartsIt) {
    Harness h{fast_policy(), true, {ipc::ResourceMode::managed, "org.custom.Consumer"}};
    prepare_managed(h);
    h.attach();
    ASSERT_TRUE(h.service.start_session(h.owner, 42, "wired", {7}));
    h.step();
    ASSERT_TRUE(h.worker_running);

    const auto sleep = h.service.release_all(h.owner, 42, 5000, "sleep");
    ASSERT_TRUE(sleep);
    EXPECT_EQ(sleep.value().at("outcome"), "revoking");
    EXPECT_EQ(sleep.value().at("revoking"), "transport");
    EXPECT_FALSE(h.service.selected_session());
    EXPECT_EQ(h.service.start_session(h.owner, 42, "wired", {7}).error().code(), ErrorCode::ipc_stale_state);
    const auto expired = h.service.release_all(h.owner, 42, 0, "sleep");
    ASSERT_TRUE(expired);
    EXPECT_EQ(expired.value().at("barrier"), "2");
    EXPECT_EQ(expired.value().at("unproven"), "transport");
    EXPECT_EQ(h.service.get_resources(h.owner).value().at("barrier.outcome"), "unproven");
    h.step(3);
    EXPECT_EQ(h.worker_stops, 1U);
    EXPECT_EQ(h.worker_starts, 1U);
    EXPECT_EQ(h.service.get_resources(h.owner).value().at("barrier.outcome"), "released");

    ASSERT_TRUE(h.service.resume_grants(h.owner, 42, 2));
    ASSERT_TRUE(h.service.start_session(h.owner, 42, "wired", {7}));
    // Abort sleep before the queued start reaches the worker.
    const auto next = h.service.release_all(h.owner, 42, 1000, "sleep");
    ASSERT_TRUE(next);
    EXPECT_EQ(next.value().at("barrier"), "3");
    EXPECT_EQ(h.service.resume_grants(h.owner, 42, 2).error().code(), ErrorCode::ipc_stale_state);
    EXPECT_FALSE(h.service.start_session(h.owner, 42, "wired", {7}));
    ASSERT_TRUE(h.service.resume_grants(h.owner, 42, 3));
    ASSERT_TRUE(h.service.resume_grants(h.owner, 42, 3));
    h.step(3);
    EXPECT_EQ(h.worker_starts, 1U);
    ASSERT_TRUE(h.service.start_session(h.owner, 42, "wired", {7}));
    h.step();
    EXPECT_EQ(h.worker_starts, 2U);
}

// #520: a killed worker the kernel still holds. The loop keeps dispatching bus
// calls, reports the transport as held, and starts nothing until it is gone.
TEST(ManagedSupervisor, SlowWorkerExitKeepsDispatchingAndStaysReportedUntilItIsGone) {
    Harness h{fast_policy(), true, {ipc::ResourceMode::managed, "org.custom.Consumer"}};
    prepare_managed(h);
    h.attach();
    h.worker_lingers = true;
    ASSERT_TRUE(h.service.start_session(h.owner, 42, "wired", {7}));
    h.step();
    ASSERT_TRUE(h.worker_running);
    const auto grant = h.service.grant_resource(h.owner, 42, "screen", 0, 0, {});
    ASSERT_TRUE(grant);
    const auto attachment = h.service.on_screen_attached();
    ASSERT_TRUE(h.service.try_activate_screen());

    ASSERT_TRUE(h.service.release_all(h.owner, 42, 60000, "sleep"));
    h.step();
    ASSERT_TRUE(h.worker_exiting);
    EXPECT_FALSE(h.service.screen_gate_open());
    ASSERT_TRUE(h.service.confirm_screen_retired(h.owner, 42, grant.value(), attachment));
    const auto scans = h.usb_scans;
    const auto cycles = h.cycles;
    h.step(5);
    EXPECT_EQ(h.cycles, cycles + 5);
    EXPECT_EQ(h.usb_scans, scans);
    auto status = h.service.get_resources(h.owner).value();
    EXPECT_EQ(status.at("barrier.outcome"), "revoking");
    EXPECT_NE(status.at("barrier.revoking").find("transport"), std::string::npos);
    EXPECT_EQ(status.at("screen.state"), "revoking");
    EXPECT_EQ(h.reports, std::vector<std::string>{"USB worker still exiting after SIGKILL"});

    h.worker_exiting = false;
    h.step();
    status = h.service.get_resources(h.owner).value();
    EXPECT_EQ(status.at("barrier.outcome"), "released");
    EXPECT_NE(status.at("screen.state"), "revoking");
    EXPECT_EQ(h.worker_stops, 1U);
}

TEST(ManagedSupervisor, NewSelectionsWaitForASlowWorkerExit) {
    for (const bool wired : {true, false}) {
        SCOPED_TRACE(wired);
        Harness h{fast_policy(), true, {ipc::ResourceMode::managed, "org.custom.Consumer"}};
        prepare_managed(h);
        h.attach();
        h.worker_lingers = true;
        ASSERT_TRUE(h.service.start_session(h.owner, 42, "wired", {7}));
        h.step();
        if (wired) {
            ASSERT_TRUE(h.supervisor.request_restart());
        } else {
            ASSERT_TRUE(h.service.start_session(h.owner, 42, "wireless", {8}));
        }
        const auto selection = h.service.selected_session();
        h.step(5);
        ASSERT_TRUE(h.worker_exiting);
        EXPECT_EQ(h.worker_starts, 1U);
        EXPECT_EQ(h.wireless_runs, 0U);
        EXPECT_FALSE(h.policy.active_transport);
        EXPECT_EQ(h.service.selected_session(), selection);

        h.worker_exiting = false;
        h.step(2);
        EXPECT_EQ(h.worker_starts, wired ? 2U : 1U);
        EXPECT_EQ(h.wireless_runs, wired ? 0U : 1U);
    }
}

TEST(ManagedSupervisor, StandaloneRunsWirelessButNoWiredWorkerDuringASlowExit) {
    Harness h{fast_policy(), true};
    h.approve_wired();
    h.attach();
    h.start();
    h.step();
    ASSERT_EQ(h.worker_starts, 1U);
    h.worker_lingers = true;
    ASSERT_TRUE(h.service.stop_projection(h.owner));
    h.step();
    ASSERT_TRUE(h.worker_exiting);

    h.approve_wireless(9, kWirelessA);
    ASSERT_TRUE(h.service.start_projection(h.owner));
    const auto scans = h.usb_scans;
    h.wireless = [&](const wr::WirelessKeep& keep) {
        // The attached wired phone does not take over from a waiting run yet.
        EXPECT_TRUE(keep(h.service.state(), std::nullopt));
        return 0;
    };
    h.step(3);
    EXPECT_EQ(h.wireless_runs, 3U);
    EXPECT_EQ(h.worker_starts, 1U);
    EXPECT_EQ(h.usb_scans, scans);

    h.worker_exiting = false;
    h.step();
    EXPECT_EQ(h.worker_starts, 2U);
}

TEST(ManagedSupervisor, SecondSleepKeepsEarlierGrantDeadlineAndWaitsForSameWorker) {
    Harness h{fast_policy(), true, {ipc::ResourceMode::managed, "org.custom.Consumer"}};
    prepare_managed(h);
    h.attach();
    ASSERT_TRUE(h.service.start_session(h.owner, 42, "wired", {7}));
    h.step();
    ASSERT_TRUE(h.worker_running);
    auto& grants = *h.service.resource_grants();
    ASSERT_TRUE(h.service.grant_resource(h.owner, 42, "audio", 0, 0, {}));
    ASSERT_TRUE(grants.begin_acquire(ipc::ResourceKind::audio, std::chrono::steady_clock::now()));
    ASSERT_TRUE(h.service.release_all(h.owner, 42, 5000, "sleep"));
    ASSERT_TRUE(h.service.resume_grants(h.owner, 42, 2));
    const auto next = h.service.release_all(h.owner, 42, 60000, "sleep");
    ASSERT_TRUE(next);
    EXPECT_EQ(next.value().at("barrier"), "3");
    EXPECT_EQ(next.value().at("revoking"), "audio,transport");
    const auto status = h.service.get_resources(h.owner);
    ASSERT_TRUE(status);
    EXPECT_LE(std::stoul(status.value().at("audio.deadline_ms_left")), 5000UL);
    const auto fence = grants.pending_retire_fence(ipc::ResourceKind::audio);
    ASSERT_TRUE(fence);
    ASSERT_TRUE(grants.report_proof(*fence, true, {}, std::chrono::steady_clock::now()));
    EXPECT_EQ(h.service.get_resources(h.owner).value().at("barrier.revoking"), "transport");
    h.step();
    EXPECT_EQ(h.worker_stops, 1U);
    EXPECT_EQ(h.service.get_resources(h.owner).value().at("barrier.outcome"), "released");
}

TEST(ManagedSupervisor, SleepFencesWirelessWaitAndLiveLinkUntilProof) {
    for (const bool connected : {false, true}) {
        Harness h{fast_policy(), true, {ipc::ResourceMode::managed, "org.custom.Consumer"}};
        prepare_managed(h);
        auto& grants = *h.service.resource_grants();
        ASSERT_TRUE(h.service.start_session(h.owner, 42, "wireless", {8}));
        const auto now = std::chrono::steady_clock::now();
        const auto use = grants.begin_acquire(ipc::ResourceKind::wifi, now);
        ASSERT_TRUE(use);
        if (connected) { ASSERT_TRUE(grants.confirm_acquired(use.value(), now)); }
        h.wireless = [&](const wr::WirelessKeep& keep) {
            EXPECT_TRUE(keep(h.service.state(), connected ? std::optional{kWirelessA} : std::nullopt));
            const auto sleep = h.service.release_all(h.owner, 42, 5000, "sleep");
            EXPECT_TRUE(sleep);
            if (!sleep) return 1;
            EXPECT_EQ(sleep.value().at("revoking"), "wifi,transport");
            EXPECT_FALSE(keep(h.service.state(), kWirelessA));
            EXPECT_FALSE(keep(h.service.state(), std::nullopt));
            EXPECT_FALSE(grants.confirm_acquired(use.value(), now));
            EXPECT_FALSE(h.service.start_session(h.owner, 42, "wireless", {8}));
            EXPECT_FALSE(h.service.grant_resource(h.owner, 42, "bluetooth", 0, 0, {}));
            return 0;
        };
        h.step(3);
        EXPECT_EQ(h.wireless_runs, 1U);
        EXPECT_EQ(h.releases, 1U);
        const auto fence = grants.pending_retire_fence(ipc::ResourceKind::wifi);
        ASSERT_TRUE(fence);
        ASSERT_TRUE(grants.report_proof(*fence, false, "quarantine", now));
        const auto partial = h.service.get_resources(h.owner);
        ASSERT_TRUE(partial);
        EXPECT_EQ(partial.value().at("barrier.outcome"), "unproven");
        EXPECT_EQ(partial.value().at("barrier.unproven"), "wifi");
        ASSERT_TRUE(grants.report_proof(*fence, true, {}, now));
        EXPECT_EQ(h.service.get_resources(h.owner).value().at("barrier.outcome"), "released");
        ASSERT_TRUE(h.service.resume_grants(h.owner, 42, 2));
        h.step(3);
        EXPECT_EQ(h.wireless_runs, 1U);
    }
}

TEST(ManagedSupervisor, RevokeForgetAndReleaseFenceWaitsAndPreventRetries) {
    Harness h{fast_policy(), true, {ipc::ResourceMode::managed, "org.custom.Consumer"}};
    prepare_managed(h);
    h.attach();
    h.step();
    EXPECT_EQ(h.worker_starts, 0U);
    ASSERT_TRUE(h.service.start_session(h.owner, 42, "wireless", {8}));
    h.wireless = [&](const wr::WirelessKeep& keep) {
        EXPECT_FALSE(keep(h.service.state(), kWirelessB));
        EXPECT_TRUE(h.service.revoke_resource(h.owner, 42, "wifi", 1, 100, "user"));
        EXPECT_FALSE(keep(h.service.state(), std::nullopt));
        return 1;
    };
    h.step(3);
    EXPECT_EQ(h.wireless_runs, 1U);
    EXPECT_EQ(h.worker_starts, 0U);
    EXPECT_EQ(h.releases, 1U);
    EXPECT_FALSE(h.service.selected_session());
    ASSERT_TRUE(h.service.start_session(h.owner, 42, "wired", {7}));
    const auto old = h.service.selected_session();
    ASSERT_TRUE(old);
    ASSERT_TRUE(h.service.start_session(h.owner, 42, "wired", {7}));
    h.service.end_session(*old);
    ASSERT_TRUE(h.service.selected_session());
    ASSERT_TRUE(h.service.release_all(h.owner, 42, 100, "sleep"));
    ASSERT_TRUE(h.service.resume_grants(h.owner, 42, 2));
    h.step();
    EXPECT_EQ(h.worker_starts, 0U);
    ASSERT_TRUE(h.service.start_session(h.owner, 42, "wired", {7}));
    // The fake commits the forget without a helper snapshot. Even a failure
    // in the external leg must fence the committed removal.
    EXPECT_EQ(h.service.forget_phone(h.owner, {7}).error().code(), ErrorCode::helper_protocol_mismatch);
    EXPECT_FALSE(h.service.selected_session());
    h.step();
    EXPECT_EQ(h.worker_starts, 0U);
}

TEST(ManagedSupervisor, ManagedWiredStartsClosedWithoutConsumerAndSyncsExplicitPauseResume) {
    Harness h{fast_policy(), true, {ipc::ResourceMode::managed, "org.custom.Consumer"}};
    prepare_managed(h);
    h.attach();
    ASSERT_TRUE(h.service.start_session(h.owner, 42, "wired", {7}));

    // Track explicit pause/resume generations synced to the supervised wired worker.
    std::vector<std::uint64_t> synced_screen_generations;
    std::uint64_t last_sent = 0;
    h.on_service_video = [&] {
        if (!h.worker_running) return;
        const auto gen = h.service.screen_generation();
        if (gen != last_sent) {
            last_sent = gen;
            synced_screen_generations.push_back(gen);
        }
        if (h.service.screen_retiring_attachment() != 0 && (gen % 2 == 1)) {
            h.service.report_screen_receiver_retired();
        }
    };

    // Session starts with gate closed and NO video consumer.
    h.step();
    EXPECT_EQ(h.worker_starts, 1U);
    EXPECT_TRUE(h.worker_running);
    EXPECT_FALSE(h.service.screen_gate_open());
    EXPECT_EQ(h.service.screen_generation() % 2, 1U);
    EXPECT_GE(h.video_accepts, 1U);

    // Grant screen and attach consumer 1: supervisor resumes (even generation).
    const auto screen_grant = h.service.grant_resource(h.owner, 42, "screen", 0, 0, {});
    ASSERT_TRUE(screen_grant.has_value());
    const auto att1 = h.service.on_screen_attached();
    ASSERT_TRUE(h.service.try_activate_screen());
    h.step();
    EXPECT_TRUE(h.service.screen_gate_open());
    ASSERT_FALSE(synced_screen_generations.empty());
    EXPECT_EQ(synced_screen_generations.back() % 2, 0U);

    // UI crashes (detach 1), UI 2 connects: supervisor pauses (odd generation),
    // worker remains running, and UI 2 waits until ConfirmScreenRetired.
    h.service.on_screen_detached(att1);
    const auto att2 = h.service.on_screen_attached();
    EXPECT_EQ(att2, 2ULL);
    h.step();
    EXPECT_TRUE(h.worker_running);
    EXPECT_FALSE(h.service.screen_gate_open());
    EXPECT_EQ(synced_screen_generations.back() % 2, 1U);
    EXPECT_FALSE(h.service.try_activate_screen());

    ASSERT_TRUE(h.service.confirm_screen_retired(h.owner, 42, screen_grant.value(), att1));
    ASSERT_TRUE(h.service.try_activate_screen());
    h.step();
    EXPECT_TRUE(h.service.screen_gate_open());
    EXPECT_EQ(synced_screen_generations.back() % 2, 0U);

    // Revoking screen removes use at once and pauses the worker without stopping it.
    ASSERT_TRUE(h.service.revoke_resource(h.owner, 42, "screen", screen_grant.value(), 500, "user"));
    h.step();
    EXPECT_EQ(h.releases, 0U);
    EXPECT_TRUE(h.worker_running);
    EXPECT_FALSE(h.service.screen_gate_open());
    EXPECT_EQ(synced_screen_generations.back() % 2, 1U);
    ASSERT_TRUE(h.service.confirm_screen_retired(h.owner, 42, screen_grant.value(), att2));
    const auto res = h.service.get_resources(h.owner);
    ASSERT_TRUE(res.has_value());
    EXPECT_EQ(res.value().at("screen.state"), "idle");
}

TEST(ManagedSupervisor, HideThenDisconnectOrRevokeRetainsFencedPauseProofViaWorkerStatus) {
    Harness h{fast_policy(), true, {ipc::ResourceMode::managed, "org.custom.Consumer"}};
    prepare_managed(h);
    h.attach();
    ASSERT_TRUE(h.service.start_session(h.owner, 42, "wired", {7}));
    h.step();
    ASSERT_TRUE(h.worker_running);

    ipc::VideoSettings video({}, aa::config::default_video_profiles(), false);
    aa::config::ContentMargins margins{{}, video.margin_offers()};
    ipc::DisplaySettings display({}, {}, false, margins);
    ipc::LiveApply apply{video, display, margins, {}};
    std::deque<std::string> worker_tokens;
    const auto drain_status = [&] {
        ASSERT_TRUE(wr::drain_worker_status(
            [&] {
                if (worker_tokens.empty()) return std::string{};
                auto next = std::move(worker_tokens.front());
                worker_tokens.pop_front();
                return next;
            },
            {apply, video, margins, {}, [&](std::uint64_t paused_gen) {
                h.service.report_screen_receiver_retired(paused_gen);
            }},
            h.fake_now));
    };

    const auto screen_grant = h.service.grant_resource(h.owner, 42, "screen", 0, 0, {});
    ASSERT_TRUE(screen_grant.has_value());
    const auto att1 = h.service.on_screen_attached();
    ASSERT_TRUE(h.service.try_activate_screen());
    ASSERT_EQ(h.service.screen_generation(), 2ULL);

    // Path A: SetScreenVisible(false) -> child acknowledges gen 3 -> UI 1 disconnects while hidden.
    // No second screen_paused token is emitted, yet ConfirmScreenRetired must unblock UI 2.
    ASSERT_TRUE(h.service.set_screen_visible(h.owner, false).has_value());
    ASSERT_EQ(h.service.screen_generation(), 3ULL);
    worker_tokens.push_back(aa::tools::screen_paused_status(3));
    drain_status();

    h.service.on_screen_detached(att1);
    const auto att2 = h.service.on_screen_attached();
    ASSERT_EQ(att2, 2ULL);
    ASSERT_EQ(h.service.screen_generation(), 3ULL);
    ASSERT_TRUE(h.service.confirm_screen_retired(h.owner, 42, screen_grant.value(), att1).has_value());
    EXPECT_EQ(h.service.screen_retiring_attachment(), 0ULL);

    // Still hidden until SetScreenVisible(true), then attachment 2 activates at generation 4.
    EXPECT_FALSE(h.service.try_activate_screen());
    ASSERT_TRUE(h.service.set_screen_visible(h.owner, true).has_value());
    ASSERT_TRUE(h.service.try_activate_screen());
    EXPECT_TRUE(h.service.screen_gate_open());
    EXPECT_EQ(h.service.screen_generation(), 4ULL);

    // Path B: SetScreenVisible(false) -> child acknowledges gen 5 -> RevokeResource while hidden.
    // No second screen_paused token is emitted, yet ConfirmScreenRetired must release to idle.
    ASSERT_TRUE(h.service.set_screen_visible(h.owner, false).has_value());
    ASSERT_EQ(h.service.screen_generation(), 5ULL);
    worker_tokens.push_back(aa::tools::screen_paused_status(5));
    drain_status();

    const auto revoked = h.service.revoke_resource(h.owner, 42, "screen", screen_grant.value(), 500, "user");
    ASSERT_TRUE(revoked.has_value());
    EXPECT_EQ(revoked.value().at("state"), "revoking");
    ASSERT_TRUE(h.service.confirm_screen_retired(h.owner, 42, screen_grant.value(), att2).has_value());
    const auto res = h.service.get_resources(h.owner);
    ASSERT_TRUE(res.has_value());
    EXPECT_EQ(res.value().at("screen.state"), "idle");
    EXPECT_EQ(res.value().at("screen.retiring_attachment"), "0");
    EXPECT_EQ(res.value().at("screen.gate"), "closed");
}

TEST(ManagedSupervisor, DelayedOldPauseAckAfterReopenCannotProveNewRetirement) {
    Harness h{fast_policy(), true, {ipc::ResourceMode::managed, "org.custom.Consumer"}};
    prepare_managed(h);
    h.attach();
    ASSERT_TRUE(h.service.start_session(h.owner, 42, "wired", {7}));
    h.step();
    ASSERT_TRUE(h.worker_running);

    ipc::VideoSettings video({}, aa::config::default_video_profiles(), false);
    aa::config::ContentMargins margins{{}, video.margin_offers()};
    ipc::DisplaySettings display({}, {}, false, margins);
    ipc::LiveApply apply{video, display, margins, {}};
    std::deque<std::string> worker_tokens;
    const auto drain_status = [&] {
        ASSERT_TRUE(wr::drain_worker_status(
            [&] {
                if (worker_tokens.empty()) return std::string{};
                auto next = std::move(worker_tokens.front());
                worker_tokens.pop_front();
                return next;
            },
            {apply, video, margins, {}, [&](std::uint64_t paused_gen) {
                h.service.report_screen_receiver_retired(paused_gen);
            }},
            h.fake_now));
    };

    const auto screen_grant = h.service.grant_resource(h.owner, 42, "screen", 0, 0, {});
    ASSERT_TRUE(screen_grant.has_value());
    const auto att1 = h.service.on_screen_attached();
    ASSERT_TRUE(h.service.try_activate_screen());
    ASSERT_EQ(h.service.screen_generation(), 2ULL);

    // Hide at gen 3, queue its pause ack (delayed), then reopen at gen 4.
    ASSERT_TRUE(h.service.set_screen_visible(h.owner, false).has_value());
    ASSERT_EQ(h.service.screen_generation(), 3ULL);
    worker_tokens.push_back(aa::tools::screen_paused_status(3));
    ASSERT_TRUE(h.service.set_screen_visible(h.owner, true).has_value());
    ASSERT_EQ(h.service.screen_generation(), 4ULL);

    // Revoke starts retirement at gen 5; ConfirmScreenRetired arrives before child processes gen 5.
    const auto revoked = h.service.revoke_resource(h.owner, 42, "screen", screen_grant.value(), 500, "user");
    ASSERT_TRUE(revoked.has_value());
    ASSERT_EQ(h.service.screen_generation(), 5ULL);
    ASSERT_TRUE(h.service.confirm_screen_retired(h.owner, 42, screen_grant.value(), att1).has_value());

    // Delayed gen-3 ack, bare legacy token, and even gen-4 token must all be rejected.
    worker_tokens.push_back(std::string{aa::tools::kScreenPausedToken});
    worker_tokens.push_back(aa::tools::screen_paused_status(4));
    drain_status();
    auto res = h.service.get_resources(h.owner);
    ASSERT_TRUE(res.has_value());
    EXPECT_EQ(res.value().at("screen.state"), "revoking");
    EXPECT_EQ(res.value().at("screen.retiring_attachment"), "1");

    // Only the matching gen-5 ack proves retirement and releases the grant.
    worker_tokens.push_back(aa::tools::screen_paused_status(5));
    drain_status();
    res = h.service.get_resources(h.owner);
    ASSERT_TRUE(res.has_value());
    EXPECT_EQ(res.value().at("screen.state"), "idle");
    EXPECT_EQ(res.value().at("screen.retiring_attachment"), "0");
}

TEST(ManagedSupervisor, ModeAndTransportChangesStartAndReapTheWiredWorker) {
    Harness h;
    h.approve_wired();
    h.attach();
    h.step();
    EXPECT_EQ(h.worker_starts, 0U);
    EXPECT_EQ(h.releases, 1U);  // pairing_only holds no listeners

    const auto consumer = h.start();
    h.step();
    EXPECT_EQ(h.worker_starts, 1U);
    EXPECT_EQ(h.policy.active_transport, ipc::ProjectionTransport::wired);

    h.idr_requests = 0;
    ASSERT_TRUE(h.service.request_idr_recovery(h.owner));
    h.step();
    EXPECT_EQ(h.idr_requests, 1U);

    // Disabling the active transport stops projection and reaps the worker.
    ASSERT_TRUE(h.service.set_transport_enabled(h.owner, "wired", false));
    EXPECT_EQ(h.service.state().projection, ipc::ProjectionState::stopped);
    h.step();
    EXPECT_FALSE(h.worker_running);
    EXPECT_EQ(h.worker_stops, 1U);
    EXPECT_FALSE(h.policy.active_transport);

    // Back on, a new StartProjection projects again; pairing_only reaps it.
    ASSERT_TRUE(h.service.set_transport_enabled(h.owner, "wired", true));
    ASSERT_TRUE(h.service.start_projection(h.owner));
    h.step();
    EXPECT_EQ(h.worker_starts, 2U);
    ASSERT_TRUE(h.service.set_projection_mode(h.owner, "pairing_only"));
    h.step();
    EXPECT_FALSE(h.worker_running);
    EXPECT_EQ(h.worker_stops, 2U);
    EXPECT_EQ(h.service.state().consumer, consumer);
}

TEST(ManagedSupervisor, ControlledRestartStartsANewWiredWorkerAtOnceWithoutCountingAFailure) {
    Harness h{fast_policy(), true};
    h.approve_wired();
    h.attach();
    EXPECT_FALSE(h.supervisor.request_restart());  // nothing runs
    h.start();
    h.step();
    ASSERT_EQ(h.worker_starts, 1U);
    // Apply now (#221): more restarts in a row than wired_attempts, all at the
    // same instant, never park or back off the phone.
    for (unsigned restart = 1; restart <= 5; ++restart) {
        ASSERT_TRUE(h.supervisor.request_restart());
        h.step();
        EXPECT_FALSE(h.worker_running);
        EXPECT_EQ(h.worker_stops, restart);
        EXPECT_FALSE(h.policy.active_transport);
        EXPECT_EQ(h.service.state().projection, ipc::ProjectionState::projecting);
        h.step();
        EXPECT_EQ(h.worker_starts, restart + 1);
        EXPECT_EQ(h.supervisor.arbiter().wired_failures({7}), 0U);
    }
    // A restart request does not outlive the projection.
    ASSERT_TRUE(h.supervisor.request_restart());
    ASSERT_TRUE(h.service.stop_projection(h.owner));
    h.step();
    ASSERT_TRUE(h.service.start_projection(h.owner));
    h.step();
    h.step();
    EXPECT_TRUE(h.worker_running);
    EXPECT_EQ(h.worker_starts, 7U);
}

// Apply now (#221) behind the packaged supervisor: the worker's statuses go
// through drain_worker_status from a fake queue.
struct ApplyRig final {
    struct Dir final {
        std::filesystem::path path;
        Dir() {
            char pattern[] = "/tmp/aa-supervisor-apply-XXXXXX";
            if (::mkdtemp(pattern) != nullptr) path = pattern;
        }
        ~Dir() {
            std::error_code ignored;
            std::filesystem::remove_all(path, ignored);
        }
    } dir;
    ipc::VideoSettings video{dir.path / "video-settings",
                             aa::config::parse_video_profiles("1280x720@30:h264").value(), true};
    aa::config::ContentMargins margins{{}, video.margin_offers()};
    ipc::DisplaySettings display{dir.path / "display-description", {}, false, margins};
    std::vector<aa::config::LiveInsetsRequest> sent{};
    std::vector<std::string> finished{};
    ipc::LiveApply apply{video, display, margins,
                         {[this](const aa::config::LiveInsetsRequest& request) -> aa::core::Result<void> {
                              sent.push_back(request);
                              return {};
                          },
                          [] { return true; },
                          [this](std::string_view outcome) { finished.emplace_back(outcome); }}};
    std::deque<std::string> queue{};  // the worker's statuses, oldest first
    unsigned limit{wr::kWorkerStatusLimit};
    Harness h;

    explicit ApplyRig(ipc::ResourceModePolicy mode = {}) : h{fast_policy(), true, mode} {
        h.policy.video = &video;
        h.policy.display = &display;
        h.policy.apply = &apply;
        h.on_worker_status = [this] {
            return wr::drain_worker_status(
                [this] {
                    if (queue.empty()) return std::string{};
                    auto front = std::move(queue.front());
                    queue.pop_front();
                    return front;
                },
                {apply, video, margins}, h.fake_now, limit);
        };
    }
    ~ApplyRig() {
        h.on_cycle = {};
        h.on_worker_status = {};
        h.policy.apply = nullptr;
        h.policy.video = nullptr;
        h.policy.display = nullptr;
    }
    // Projecting on wired; the phone selected its stream. Then one apply of
    // insets (left 200) and a path switch: the insets are in flight.
    void apply_insets_and_path() {
        h.approve_wired();
        h.attach();
        h.start();
        h.step();
        ASSERT_TRUE(h.worker_running);
        const auto offer = video.begin_phone(std::nullopt);
        display.begin_phone(std::nullopt);
        ASSERT_TRUE(margins.begin(aa::config::offer_extents(offer)));
        queue.push_back("1280x720@30:h264");  // the worker reports the selection
        h.step();
        ASSERT_TRUE(video.selected_profile());
        ASSERT_TRUE(video.set_path(ipc::kCopyVideo));
        ASSERT_TRUE(display.set({{"content_insets.top", "0"}, {"content_insets.bottom", "0"},
                                 {"content_insets.left", "200"}, {"content_insets.right", "0"},
                                 {"width", "1280"}, {"height", "720"}}, std::nullopt));
        ASSERT_EQ(call(), ipc::LiveApply::Reply::applying);
        ASSERT_EQ(sent.size(), 1U);
    }
    // ApplySettingsNow on the rig's clock.
    ipc::LiveApply::Reply call() { return apply.apply(h.service.viewport(), true, h.fake_now); }
    [[nodiscard]] std::string status(const std::string& key) const {
        const auto all = apply.status();
        const auto found = all.find(key);
        return found == all.end() ? std::string{} : found->second;
    }
};

// Review of #439 round 2: a managed session settles live settings like a
// standalone one; a path report or the path timeout ends the batch.
TEST(ManagedSupervisor, ManagedApplySettlesByPathReportOrTimeout) {
    for (const bool report : {true, false}) {
        ApplyRig rig{{ipc::ResourceMode::managed, "org.custom.Consumer"}};
        prepare_managed(rig.h);
        rig.h.attach();
        ASSERT_TRUE(rig.h.service.start_session(rig.h.owner, 42, "wired", {7}));
        rig.h.step();
        ASSERT_TRUE(rig.h.worker_running);
        (void)rig.video.begin_phone(std::nullopt);
        rig.queue.push_back("1280x720@30:h264");
        rig.h.step();
        ASSERT_TRUE(rig.video.selected_profile());
        ASSERT_TRUE(rig.video.set_path(ipc::kCopyVideo));
        ASSERT_EQ(rig.call(), ipc::LiveApply::Reply::applying);
        if (report) {
            const auto settings = rig.h.service.video_settings(rig.h.owner);
            ASSERT_TRUE(settings);
            const auto projection = std::stoull(settings.value().at("projection"));
            ASSERT_TRUE(rig.video.report_path(projection, "nvdec_cpu", "", false));
        } else {
            rig.h.fake_now += ipc::LiveApply::kPathTimeout + 1s;
        }
        rig.h.step();
        EXPECT_NE(rig.status("outcome"), "applying") << (report ? "report" : "timeout");
        EXPECT_EQ(rig.finished.size(), 1U);
    }
}

TEST(ManagedSupervisor, NavigationIntentFollowsWorkerStatusAndResetsWithLink) {
    ApplyRig rig;
    std::vector<std::optional<bool>> seen;
    std::deque<std::string> queue{"navigation_request", "navigation_reset", "link_reset", "navigation_release", ""};
    ASSERT_TRUE(wr::drain_worker_status([&] {
        auto front = queue.front();
        queue.pop_front();
        return front;
    }, {rig.apply, rig.video, rig.margins, [&](std::optional<bool> request) {
        seen.push_back(request);
    }}, rig.h.fake_now));
    EXPECT_EQ(seen, (std::vector<std::optional<bool>>{true, std::nullopt, std::nullopt, false}));
}

TEST(ManagedSupervisor, WorkerLinkResetIsReadBeforeApplyNowSettlesTheTurn) {
    // Review of #356 round 7: a ReportVideoPath and the worker's link_reset in
    // one turn never settle the batch as applied when the new link came up
    // before the worker read the request (it advertised the launch screen).
    ApplyRig rig;
    rig.apply_insets_and_path();
    rig.queue.push_back(aa::tools::live_insets_status(rig.sent.back().id, true));
    rig.h.step();
    ASSERT_EQ(rig.status("insets"), "applied");
    EXPECT_EQ(rig.status("outcome"), "applying");  // the path still switches

    // One turn: the bus delivers the path report, the worker its reset.
    rig.h.on_cycle = [&] { EXPECT_TRUE(rig.video.report_path(1, "nvdec_cpu", "", false)); };
    rig.queue.push_back(std::string{aa::tools::kLinkResetToken});
    rig.queue.push_back(aa::tools::link_advertised_status({})  /* the launch screen */);
    rig.queue.push_back("1280x720@30:h264");  // the new link selects its stream (#367 round 9)
    rig.h.step();
    EXPECT_EQ(rig.status("outcome"), "failed");
    EXPECT_EQ(rig.status("reason"), "link_reset");
    EXPECT_EQ(rig.finished, std::vector<std::string>{"failed"});
    EXPECT_EQ(rig.sent.size(), 1U);  // nothing replayed on the new link
}

TEST(ManagedSupervisor, ARelinkThatAdvertisedTheLatestInsetsKeepsThemApplied) {
    // #361: the worker advertises the latest request's insets on a new link,
    // so the batch settles as applied and nothing goes out again.
    ApplyRig rig;
    rig.apply_insets_and_path();
    ASSERT_TRUE(rig.video.report_path(1, "nvdec_cpu", "", false));
    rig.h.step();
    ASSERT_EQ(rig.status("path"), "applied");
    ASSERT_EQ(rig.status("outcome"), "applying");  // the insets are in flight
    const auto id = rig.sent.back().id;
    // The old link drops the request unanswered; the new link advertises it.
    rig.queue.push_back(std::string{aa::tools::kLinkResetToken});
    rig.queue.push_back(aa::tools::link_advertised_status({aa::config::ScreenInsets{0, 0, 200, 0}, aa::config::ScreenInsets{}}));
    rig.queue.push_back("1280x720@30:h264");  // the new link selects its stream (#367 round 9)
    rig.queue.push_back(aa::tools::live_insets_status(id, false));
    rig.h.step();
    EXPECT_TRUE(rig.queue.empty());
    EXPECT_EQ(rig.status("insets"), "applied");
    EXPECT_EQ(rig.status("reason"), "");
    EXPECT_EQ(rig.status("outcome"), "applied");
    EXPECT_EQ(rig.finished, std::vector<std::string>{"applied"});
    EXPECT_EQ(rig.sent.size(), 1U);
    // The new link has them: calling again finds nothing to apply.
    EXPECT_EQ(rig.call(), ipc::LiveApply::Reply::nothing_to_apply);

    // A relink after the batch settled changes nothing either.
    rig.queue.push_back(std::string{aa::tools::kLinkResetToken});
    rig.queue.push_back(aa::tools::link_advertised_status({aa::config::ScreenInsets{0, 0, 200, 0}, aa::config::ScreenInsets{}}));
    rig.queue.push_back("1280x720@30:h264");  // the new link selects its stream (#367 round 9)
    rig.h.step();
    EXPECT_EQ(rig.status("outcome"), "applied");
    EXPECT_EQ(rig.finished.size(), 1U);
    EXPECT_EQ(rig.call(), ipc::LiveApply::Reply::nothing_to_apply);
    EXPECT_EQ(rig.sent.size(), 1U);
}

TEST(ManagedSupervisor, OnlyTheNewLinksSelectionSettlesARelink) {
    // #367 round 9 (bot P2, r4891457668): the worker's selection_reset goes
    // separately from its queued statuses, so link_reset and link_advertised
    // can arrive first. The old link's selection never settles the wait.
    ApplyRig rig;
    rig.apply_insets_and_path();
    ASSERT_TRUE(rig.video.report_path(1, "nvdec_cpu", "", false));
    rig.h.step();
    ASSERT_EQ(rig.status("path"), "applied");
    rig.queue.push_back(std::string{aa::tools::kLinkResetToken});
    rig.queue.push_back(aa::tools::link_advertised_status({aa::config::ScreenInsets{0, 0, 200, 0}, aa::config::ScreenInsets{}}));
    rig.h.step();
    EXPECT_FALSE(rig.video.selected_profile());
    EXPECT_EQ(rig.status("insets"), "pending");
    EXPECT_EQ(rig.status("outcome"), "applying");
    EXPECT_TRUE(rig.finished.empty());
    rig.queue.push_back(std::string{aa::tools::kVideoSelectionResetToken});  // the delayed reset
    rig.h.step();
    EXPECT_EQ(rig.status("insets"), "pending");
    rig.queue.push_back("1280x720@30:h264");  // the new link selects its stream
    rig.h.step();
    EXPECT_EQ(rig.status("insets"), "applied");
    EXPECT_EQ(rig.status("outcome"), "applied");
    EXPECT_EQ(rig.finished, std::vector<std::string>{"applied"});
    EXPECT_EQ(rig.sent.size(), 1U);
}

TEST(ManagedSupervisor, AWorkerStatusBacklogIsReadBeforeTheBatchSettles) {
    // Review of #356 round 8, P2-1: more statuses than the old 8 per turn,
    // with the echo and a launch-screen reset at the end.
    ApplyRig rig;
    rig.apply_insets_and_path();
    ASSERT_TRUE(rig.video.report_path(1, "nvdec_cpu", "", false));
    rig.h.step();
    for (int i = 0; i < 12; ++i) rig.queue.push_back(aa::tools::live_insets_status(9000, false));
    rig.queue.push_back(aa::tools::live_insets_status(rig.sent.back().id, true));
    for (int i = 0; i < 13; ++i) rig.queue.push_back(aa::tools::live_insets_status(9000, false));
    rig.queue.push_back(std::string{aa::tools::kLinkResetToken});
    rig.queue.push_back(aa::tools::link_advertised_status({})  /* the launch screen */);
    rig.queue.push_back("1280x720@30:h264");  // the new link selects its stream (#367 round 9)
    rig.h.step();
    EXPECT_TRUE(rig.queue.empty());
    EXPECT_EQ(rig.status("outcome"), "failed");
    EXPECT_EQ(rig.status("reason"), "link_reset");
    EXPECT_EQ(rig.finished, std::vector<std::string>{"failed"});
}

TEST(ManagedSupervisor, AnAnswerQueuedBeforeTheBusCallsCountsForApplySettingsNow) {
    // Review of #356 round 9, P3-1: ApplySettingsNow at the insets deadline,
    // with the echo already queued, neither fails nor sends again.
    ApplyRig rig;
    rig.apply_insets_and_path();
    rig.h.fake_now += ipc::LiveApply::kInsetsTimeout;
    rig.queue.push_back(aa::tools::live_insets_status(rig.sent.back().id, true));
    rig.h.on_cycle = [&] { EXPECT_EQ(rig.call(), ipc::LiveApply::Reply::applying); };
    rig.h.step();
    rig.h.on_cycle = {};
    EXPECT_EQ(rig.sent.size(), 1U);
    EXPECT_EQ(rig.status("insets"), "applied");
    EXPECT_EQ(rig.status("reason"), "");
    EXPECT_TRUE(rig.finished.empty());  // the path still switches
}

TEST(ManagedSupervisor, ControlledRestartEndsTheWirelessRunAndRunsItAgain) {
    Harness h;
    h.approve_wireless(9, kWirelessA);
    bool restarted = false;
    h.wireless = [&](const wr::WirelessKeep& keep) {
        const auto state = h.service.state();
        EXPECT_TRUE(keep(state, std::nullopt));
        if (!restarted) {
            restarted = true;
            EXPECT_TRUE(h.supervisor.request_restart());
            EXPECT_FALSE(keep(state, std::nullopt));
        }
        return 0;
    };
    h.start();
    ASSERT_TRUE(h.service.set_transport_enabled(h.owner, "wired", false));
    h.step();
    EXPECT_EQ(h.wireless_runs, 1U);
    h.step();
    EXPECT_EQ(h.wireless_runs, 2U);  // no backoff after a controlled restart
}

// #495: a controlled restart in managed mode keeps the StartSession selection.
const ipc::ResourceModePolicy kManaged{ipc::ResourceMode::managed, "org.custom.Consumer"};

unsigned stopped_events(const Harness& h) {
    return static_cast<unsigned>(std::count_if(h.events.events.begin(), h.events.events.end(), [](const auto& event) {
        const auto* changed = std::get_if<ipc::StateChanged>(&event);
        return changed && changed->projection == ipc::ProjectionState::stopped;
    }));
}

TEST(ManagedListeners, WiredWaitOwnsListenersUntilClearedAndNextStartOpensFresh) {
    Harness h{fast_policy(), true, kManaged};
    prepare_managed(h);
    unsigned opens = 0;
    h.policy.check_ready = [&] { ++opens; return aa::core::Result<void>{}; };
    h.step();
    EXPECT_EQ(opens, 0U);
    ASSERT_TRUE(h.service.start_session(h.owner, 42, "wired", {7}));
    h.step(2);
    EXPECT_EQ(opens, 1U);
    EXPECT_EQ(h.worker_starts, 0U);
    ASSERT_TRUE(h.service.start_session(h.owner, 42, "wired", {}));
    h.step(2);
    EXPECT_EQ(h.releases, 1U);

    h.attach();
    h.on_worker_start = [&] { EXPECT_EQ(opens, 2U); };
    ASSERT_TRUE(h.service.start_session(h.owner, 42, "wired", {7}));
    h.step();
    ASSERT_TRUE(h.worker_running);
    h.worker_running = false;
    h.step(2);
    EXPECT_EQ(h.releases, 2U);
    EXPECT_FALSE(h.service.selected_session());
}

TEST(ManagedListeners, ReleaseAllDuringOpenCancelsDispatchAndClosesListeners) {
    Harness h{fast_policy(), true, kManaged};
    prepare_managed(h);
    h.attach();
    h.policy.check_ready = [&] {
        EXPECT_TRUE(h.service.release_all(h.owner, 42, 1000, "sleep"));
        return aa::core::Result<void>{};
    };
    ASSERT_TRUE(h.service.start_session(h.owner, 42, "wired", {7}));
    h.step(2);
    EXPECT_EQ(h.worker_starts, 0U);
    EXPECT_EQ(h.releases, 1U);
    EXPECT_FALSE(h.service.selected_session());
}

TEST(ManagedListeners, FailedOpenEndsOnlyThisRequestAndFailedSpawnReleasesMedia) {
    Harness h{fast_policy(), true, kManaged};
    prepare_managed(h);
    h.attach();
    const auto stopped = stopped_events(h);
    h.policy.check_ready = []() -> aa::core::Result<void> {
        return aa::Error{ErrorCode::session_illegal_transition};
    };
    ASSERT_TRUE(h.service.start_session(h.owner, 42, "wired", {7}));
    h.step(2);
    EXPECT_FALSE(h.service.selected_session());
    EXPECT_EQ(h.worker_starts, 0U);
    EXPECT_EQ(stopped_events(h), stopped + 1);
    h.policy.check_ready = [] { return aa::core::Result<void>{}; };
    h.spawn_fails = true;
    ASSERT_TRUE(h.service.start_session(h.owner, 42, "wired", {7}));
    h.step();
    EXPECT_EQ(h.releases, 1U);
    EXPECT_EQ(stopped_events(h), stopped + 2);
}

TEST(ManagedListeners, WirelessKeepsBorrowedSocketsUntilRunReturnsThenReopensForReplacement) {
    Harness h{fast_policy(), true, kManaged};
    prepare_managed(h);
    unsigned opens = 0;
    h.policy.check_ready = [&] { ++opens; return aa::core::Result<void>{}; };
    h.wireless = [&](const wr::WirelessKeep&) {
        EXPECT_EQ(opens, h.wireless_runs);
        if (opens == 1) {
            EXPECT_TRUE(h.service.start_session(h.owner, 42, "wireless", {9}));
            EXPECT_EQ(h.releases, 0U);
        }
        return 1;
    };
    ASSERT_TRUE(h.service.start_session(h.owner, 42, "wireless", {8}));
    h.step();
    EXPECT_EQ(h.releases, 1U);
    h.step();
    EXPECT_EQ(h.wireless_runs, 2U);
    EXPECT_EQ(h.releases, 2U);
    EXPECT_FALSE(h.service.selected_session());
}

TEST(ManagedRestart, WiredKeepsTheSelectionAndRetiresTheScreen) {
    Harness h{fast_policy(), true, kManaged};
    prepare_managed(h);
    h.attach();
    EXPECT_FALSE(h.supervisor.request_restart());  // nothing runs
    ASSERT_TRUE(h.service.start_session(h.owner, 42, "wired", {7}));
    const auto selection = h.service.selected_session();
    h.step();
    const auto grant = h.service.grant_resource(h.owner, 42, "screen", 0, 0, {});
    ASSERT_TRUE(grant);
    const auto attachment = h.service.on_screen_attached();
    ASSERT_TRUE(h.service.try_activate_screen());
    const auto stopped = stopped_events(h);

    ASSERT_TRUE(h.supervisor.request_restart());
    h.step();
    EXPECT_FALSE(h.worker_running);
    EXPECT_FALSE(h.policy.active_transport);
    EXPECT_EQ(h.service.selected_session(), selection);
    EXPECT_EQ(h.service.state().projection, ipc::ProjectionState::projecting);
    // The old picture is retired like at any session end.
    EXPECT_FALSE(h.service.screen_gate_open());
    EXPECT_EQ(h.service.screen_retiring_attachment(), attachment);

    h.step();
    EXPECT_EQ(h.worker_starts, 2U);
    EXPECT_EQ(h.policy.active_transport, ipc::ProjectionTransport::wired);
    (void)h.service.on_screen_attached();
    EXPECT_FALSE(h.service.try_activate_screen());
    ASSERT_TRUE(h.service.confirm_screen_retired(h.owner, 42, grant.value(), attachment));
    EXPECT_TRUE(h.service.try_activate_screen());

    h.step(5);
    EXPECT_EQ(h.worker_starts, 2U);  // one request, one restart
    EXPECT_EQ(h.worker_stops, 1U);
    EXPECT_EQ(h.releases, 0U);
    EXPECT_EQ(stopped_events(h), stopped);
}

TEST(ManagedRestart, WirelessKeepsTheSelectionAndWaitsForBothProofs) {
    for (const auto last : {ipc::ResourceKind::wifi, ipc::ResourceKind::bluetooth}) {
        Harness h{fast_policy(), true, kManaged};
        prepare_managed(h);
        auto& grants = *h.service.resource_grants();
        ASSERT_TRUE(h.service.start_session(h.owner, 42, "wireless", {8}));
        const auto selection = h.service.selected_session();
        const auto stopped = stopped_events(h);
        const auto now = std::chrono::steady_clock::now();
        h.wireless = [&](const wr::WirelessKeep& keep) {
            const auto wifi = grants.begin_acquire(ipc::ResourceKind::wifi, now);
            const auto bluetooth = grants.begin_acquire(ipc::ResourceKind::bluetooth, now);
            EXPECT_TRUE(wifi && bluetooth);
            if (!wifi || !bluetooth) return 1;
            EXPECT_TRUE(grants.confirm_acquired(wifi.value(), now));
            EXPECT_TRUE(grants.confirm_acquired(bluetooth.value(), now));
            EXPECT_TRUE(keep(h.service.state(), kWirelessA));
            EXPECT_TRUE(h.supervisor.request_restart());
            EXPECT_FALSE(keep(h.service.state(), kWirelessA));
            EXPECT_FALSE(keep(h.service.state(), kWirelessA));  // stays ended while it unwinds
            EXPECT_TRUE(grants.end_use(wifi.value(), now));
            EXPECT_TRUE(grants.end_use(bluetooth.value(), now));
            return 0;
        };
        h.step();
        EXPECT_EQ(h.service.selected_session(), selection);
        EXPECT_EQ(h.service.state().projection, ipc::ProjectionState::projecting);
        EXPECT_FALSE(h.policy.active_transport);
        h.wireless = [&](const wr::WirelessKeep& keep) {
            EXPECT_TRUE(keep(h.service.state(), kWirelessA));  // the request is spent
            EXPECT_EQ(stopped_events(h), stopped);
            return 0;
        };
        h.step(3);
        EXPECT_EQ(h.wireless_runs, 1U);
        const auto first = last == ipc::ResourceKind::wifi ? ipc::ResourceKind::bluetooth : ipc::ResourceKind::wifi;
        ASSERT_TRUE(grants.pending_retire_fence(first));
        ASSERT_TRUE(grants.report_proof(*grants.pending_retire_fence(first), true, {}, now));
        h.step(3);
        EXPECT_EQ(h.wireless_runs, 1U);
        ASSERT_TRUE(grants.report_proof(*grants.pending_retire_fence(last), true, {}, now));
        h.step();
        EXPECT_EQ(h.wireless_runs, 2U);
        EXPECT_EQ(h.named, kWirelessA);
        // The replacement ended by itself: an ordinary end.
        EXPECT_FALSE(h.service.selected_session());
        h.step(3);
        EXPECT_EQ(h.wireless_runs, 2U);
    }
}

TEST(ManagedRestart, WiredLosesToAReleaseSelectionChangeOrForgottenPhone) {
    struct Case final {
        const char* name;
        std::function<void(Harness&)> act;
        unsigned wireless_runs;
    };
    const std::vector<Case> cases{
        {"release", [](Harness& h) { ASSERT_TRUE(h.service.release_all(h.owner, 42, 5000, "sleep"));
                                     ASSERT_TRUE(h.service.resume_grants(h.owner, 42, 2)); }, 0},
        {"clear", [](Harness& h) { ASSERT_TRUE(h.service.start_session(h.owner, 42, "wired", {})); }, 0},
        {"other phone", [](Harness& h) { ASSERT_TRUE(h.service.start_session(h.owner, 42, "wireless", {8})); }, 1},
        {"approval removed", [](Harness& h) { h.approved.erase(h.approved.begin()); }, 0},
        {"unregister", [](Harness& h) { ASSERT_TRUE(h.service.unregister_consumer(h.owner)); }, 0},
    };
    for (const auto& test : cases) {
        for (const bool in_gap : {false, true}) {
            SCOPED_TRACE(std::string{test.name} + (in_gap ? " after the worker stopped" : " with the request"));
            Harness h{fast_policy(), true, kManaged};
            prepare_managed(h);
            h.attach();
            ASSERT_TRUE(h.service.start_session(h.owner, 42, "wired", {7}));
            h.step();
            ASSERT_TRUE(h.supervisor.request_restart());
            if (in_gap) {
                h.step();
                ASSERT_FALSE(h.worker_running);
                ASSERT_TRUE(h.service.selected_session());
            }
            test.act(h);
            h.step(4);
            EXPECT_FALSE(h.worker_running);
            EXPECT_EQ(h.worker_starts, 1U);
            EXPECT_EQ(h.wireless_runs, test.wireless_runs);
            EXPECT_FALSE(h.service.selected_session());
        }
    }
}

TEST(ManagedRestart, WirelessLosesToARevokeSelectionChangeOrForgottenPhone) {
    struct Case final {
        const char* name;
        std::function<void(Harness&)> act;
        unsigned worker_starts;
    };
    const std::vector<Case> cases{
        {"wifi revoked", [](Harness& h) { EXPECT_TRUE(h.service.revoke_resource(h.owner, 42, "wifi", 1, 100, "user")); }, 0},
        {"bluetooth revoked", [](Harness& h) { EXPECT_TRUE(h.service.revoke_resource(h.owner, 42, "bluetooth", 1, 100, "user")); }, 0},
        {"wifi lost", [](Harness& h) {
             auto& grants = *h.service.resource_grants();
             if (const auto fence = grants.pending_retire_fence(ipc::ResourceKind::wifi)) {
                 EXPECT_TRUE(grants.report_proof(*fence, false, "helper_unavailable", std::chrono::steady_clock::now()));
             } else {
                 EXPECT_TRUE(h.service.revoke_resource(h.owner, 42, "wifi", 1, 0, "user"));
             }
         }, 0},
        {"other phone", [](Harness& h) { EXPECT_TRUE(h.service.start_session(h.owner, 42, "wired", {7})); }, 1},
        {"approval removed", [](Harness& h) { h.approved.erase(h.approved.begin() + 1); }, 0},
    };
    enum class When { with_request, unwinding, waiting_for_proof };
    for (const auto& test : cases) {
        for (const auto when : {When::with_request, When::unwinding, When::waiting_for_proof}) {
            SCOPED_TRACE(std::string{test.name} + " at " + std::to_string(static_cast<int>(when)));
            Harness h{fast_policy(), true, kManaged};
            prepare_managed(h);
            h.attach();
            auto& grants = *h.service.resource_grants();
            ASSERT_TRUE(h.service.start_session(h.owner, 42, "wireless", {8}));
            const auto now = std::chrono::steady_clock::now();
            h.wireless = [&](const wr::WirelessKeep& keep) {
                const auto wifi = grants.begin_acquire(ipc::ResourceKind::wifi, now);
                EXPECT_TRUE(wifi);
                if (!wifi) return 1;
                EXPECT_TRUE(grants.confirm_acquired(wifi.value(), now));
                EXPECT_TRUE(h.supervisor.request_restart());
                if (when == When::with_request) test.act(h);
                EXPECT_FALSE(keep(h.service.state(), kWirelessA));
                if (when == When::unwinding) test.act(h);
                if (!grants.pending_retire_fence(ipc::ResourceKind::wifi)) {
                    EXPECT_TRUE(grants.end_use(wifi.value(), now));
                }
                return 0;
            };
            h.step();
            if (when == When::waiting_for_proof) {
                ASSERT_TRUE(h.service.selected_session());
                test.act(h);
            }
            h.step(2);
            if (const auto fence = grants.pending_retire_fence(ipc::ResourceKind::wifi)) {
                ASSERT_TRUE(grants.report_proof(*fence, true, {}, now));
            }
            h.step(4);
            EXPECT_EQ(h.wireless_runs, 1U);
            EXPECT_EQ(h.worker_starts, test.worker_starts);
            EXPECT_EQ(h.service.selected_session().has_value(), test.worker_starts == 1);
        }
    }
}

TEST(ManagedRestart, ARequestDiesWithItsRunAndAFailedReplacementIsNotRetried) {
    Harness h{fast_policy(), true, kManaged};
    prepare_managed(h);
    h.attach();
    // The worker ends by itself before the request is read.
    ASSERT_TRUE(h.service.start_session(h.owner, 42, "wired", {7}));
    h.step();
    ASSERT_TRUE(h.supervisor.request_restart());
    h.worker_running = false;
    h.step(3);
    EXPECT_EQ(h.worker_starts, 1U);
    EXPECT_FALSE(h.service.selected_session());
    // The same phone again: the old request doesn't touch the new session.
    ASSERT_TRUE(h.service.start_session(h.owner, 42, "wired", {7}));
    h.step(3);
    EXPECT_TRUE(h.worker_running);
    EXPECT_EQ(h.worker_starts, 2U);
    EXPECT_EQ(h.worker_stops, 0U);

    // A replacement that exits at once ends the session.
    ASSERT_TRUE(h.supervisor.request_restart());
    h.step(2);
    EXPECT_EQ(h.worker_starts, 3U);
    h.worker_running = false;
    h.step(5);
    EXPECT_EQ(h.worker_starts, 3U);
    EXPECT_FALSE(h.service.selected_session());

    // So does one that can't be spawned.
    ASSERT_TRUE(h.service.start_session(h.owner, 42, "wired", {7}));
    h.step();
    ASSERT_TRUE(h.supervisor.request_restart());
    h.spawn_fails = true;
    h.step(5);
    EXPECT_EQ(h.reports.size(), 1U);
    EXPECT_FALSE(h.service.selected_session());
    h.spawn_fails = false;

    // Wireless: a request the run never read doesn't reach the next one, and
    // a failing replacement ends the session.
    h.wireless = [&](const wr::WirelessKeep&) {
        EXPECT_TRUE(h.supervisor.request_restart());
        return 0;
    };
    ASSERT_TRUE(h.service.start_session(h.owner, 42, "wireless", {8}));
    h.step(2);
    EXPECT_EQ(h.wireless_runs, 1U);
    EXPECT_FALSE(h.service.selected_session());
    h.wireless = [&](const wr::WirelessKeep& keep) {
        EXPECT_TRUE(keep(h.service.state(), kWirelessA));
        if (h.wireless_runs == 3) return 1;
        EXPECT_TRUE(h.supervisor.request_restart());
        EXPECT_FALSE(keep(h.service.state(), kWirelessA));
        return 0;
    };
    ASSERT_TRUE(h.service.start_session(h.owner, 42, "wireless", {8}));
    h.step(5);
    EXPECT_EQ(h.wireless_runs, 3U);
    EXPECT_FALSE(h.service.selected_session());
}

TEST(ManagedRestart, AFailed1080p60DecoderGetsTheBaselineOffer) {
    // The path of the issue: ReportVideoPath, LiveApply, request_restart(),
    // a new phone session with a smaller offer, in the same projection.
    for (const std::string transport : {"wired", "wireless"}) {
        SCOPED_TRACE(transport);
        const ApplyRig::Dir dir;
        ipc::VideoSettings video{dir.path / "video-settings", aa::config::default_video_profiles(), false};
        aa::config::ContentMargins margins{{}, video.margin_offers()};
        ipc::DisplaySettings display{dir.path / "display-description", {}, false, margins};
        Harness h{fast_policy(), true, kManaged};
        ipc::LiveApply apply{video, display, margins, {{}, [&] { return h.supervisor.request_restart(); }}};
        h.policy.video = &video;
        h.policy.apply = &apply;
        prepare_managed(h);
        h.attach();
        ASSERT_TRUE(h.service.set_video_choice(h.owner, true, "nvdec_cpu"));
        ASSERT_TRUE(h.service.report_video_support(h.owner, "nvdec_cpu", ""));
        std::vector<aa::protocol::VideoProfile> firsts;
        const auto offer = [&] { firsts.push_back(video.begin_phone(std::nullopt).front()); };
        h.on_worker_start = offer;
        const auto fail_decoder = [&] {
            const auto settings = h.service.video_settings(h.owner);
            ASSERT_TRUE(settings);
            EXPECT_EQ(settings.value().at("projection"), "1");
            ASSERT_TRUE(h.service.report_video_path(h.owner, 1, "", "decode_failed", false));
        };
        h.wireless = [&](const wr::WirelessKeep& keep) {
            offer();
            fail_decoder();
            apply.tick(std::nullopt, h.fake_now);
            const bool kept = keep(h.service.state(), kWirelessA);
            video.end_phone();
            return h.wireless_runs == 1 && kept ? 1 : 0;
        };
        ASSERT_TRUE(h.service.start_session(h.owner, 42, transport, {transport == "wired" ? 7U : 8U}));
        h.step();
        if (transport == "wired") {
            fail_decoder();
            h.step(2);
            ASSERT_EQ(firsts.size(), 2U);
            fail_decoder();  // the retry fails too: no second restart
        }
        h.step(4);
        ASSERT_EQ(firsts.size(), 2U);
        EXPECT_EQ(firsts[0], aa::config::kZeroCopyVideoProfile);
        EXPECT_NE(firsts[1], aa::config::kZeroCopyVideoProfile);
        h.policy.video = nullptr;
        h.policy.apply = nullptr;
    }
}

TEST(ManagedSupervisor, StopProjectionAndOwnerLossReapTheWiredWorker) {
    Harness h;
    h.approve_wired();
    h.attach();
    h.start();
    h.step();
    ASSERT_TRUE(h.worker_running);
    ASSERT_TRUE(h.service.stop_projection(h.owner));
    h.step();
    EXPECT_FALSE(h.worker_running);
    EXPECT_EQ(h.worker_stops, 1U);

    ASSERT_TRUE(h.service.start_projection(h.owner));
    h.step();
    ASSERT_TRUE(h.worker_running);
    ASSERT_TRUE(h.service.unregister_consumer(h.owner));
    h.step();
    EXPECT_FALSE(h.worker_running);
    EXPECT_EQ(h.worker_stops, 2U);
}

TEST(ManagedSupervisor, WirelessFailureKeepsRegistrationModeAndTransports) {
    Harness h;
    h.approve_wireless(9, kWirelessA);
    h.wireless = [](const wr::WirelessKeep&) { return 1; };  // e.g. an audio sink failure
    const auto consumer = h.start();
    ASSERT_TRUE(h.service.set_transport_enabled(h.owner, "wired", false));
    h.step();
    EXPECT_EQ(h.wireless_runs, 1U);
    // Contained to the transport: the supervisor goes on with the same state.
    EXPECT_EQ(h.service.state().consumer, consumer);
    EXPECT_EQ(h.service.state().projection, ipc::ProjectionState::projecting);
    EXPECT_TRUE(h.policy.ready);
    EXPECT_FALSE(h.policy.wired);
    EXPECT_FALSE(h.policy.active_transport);
    // Backed off, then retried.
    h.step();
    EXPECT_EQ(h.wireless_runs, 1U);
    EXPECT_TRUE(h.step_until([&] { return h.wireless_runs >= 2; }));

    // A process-level stop (signal, stdout log) still ends the supervisor.
    h.process_running = false;
    std::this_thread::sleep_for(50ms);
    EXPECT_EQ(h.supervisor.step(aa::core::Milliseconds{0}), std::optional<int>{1});
}

TEST(ManagedSupervisor, FailingWiredPhoneFallsBackToWirelessThenRetriesAfterReplug) {
    auto policy = fast_policy();
    policy.max_backoff = 250ms;
    Harness h{policy};
    h.approve_wired();
    h.approve_wireless(9, kWirelessA);
    h.attach();
    // Wireless waits with no session until `keep` ends it or the cap passes.
    unsigned preempted = 0;
    unsigned waited_out = 0;
    h.wireless = [&](const wr::WirelessKeep& keep) {
        const auto until = std::chrono::steady_clock::now() + 100ms;
        while (keep(h.service.state(), std::nullopt)) {
            if (std::chrono::steady_clock::now() >= until) {
                ++waited_out;
                return 0;
            }
            std::this_thread::sleep_for(1ms);
        }
        ++preempted;
        return 0;
    };
    h.start();
    // The worker exits at once each time (locked phone, admission refused).
    // Wireless waits during each backoff and gives way when wired may retry.
    for (unsigned attempt = 1; attempt <= 3; ++attempt) {
        ASSERT_TRUE(h.step_until([&] { return h.worker_starts == attempt; })) << attempt;
        h.worker_running = false;
        h.step();
    }
    EXPECT_EQ(h.supervisor.arbiter().wired_failures({7}), 3U);
    EXPECT_EQ(waited_out, 0U);
    EXPECT_GE(preempted, 2U);
    // Parked: wireless keeps waiting while the failing phone stays plugged in.
    h.step();
    EXPECT_EQ(waited_out, 1U);
    EXPECT_EQ(h.worker_starts, 3U);
    EXPECT_EQ(h.service.state().projection, ipc::ProjectionState::projecting);

    // Unplugged long enough, then plugged in again: wired gets a fresh try.
    h.attached.clear();
    h.step();
    h.attach();
    ASSERT_TRUE(h.step_until([&] { return h.worker_starts == 4; }));
}

TEST(ManagedSupervisor, PhonePluggedInWhileWirelessWaitsTakesOver) {
    Harness h;
    h.approve_wired();
    h.approve_wireless(9, kWirelessA);
    unsigned turns = 0;
    h.wireless = [&](const wr::WirelessKeep& keep) {
        // Waits with no session; the phone is plugged in on the fifth turn.
        while (keep(h.service.state(), std::nullopt)) {
            if (++turns == 5) h.attach();
            if (turns > 1000) return 9;
        }
        return 0;
    };
    h.start();
    h.step();
    EXPECT_EQ(h.wireless_runs, 1U);
    EXPECT_GE(turns, 5U);
    EXPECT_LT(turns, 1000U);
    h.step();
    EXPECT_EQ(h.worker_starts, 1U);
    EXPECT_EQ(h.policy.active_transport, ipc::ProjectionTransport::wired);

    // A live wireless session is never preempted.
    Harness live;
    live.approve_wired();
    live.approve_wireless(9, kWirelessA);
    live.attach();
    live.wireless_idle = false;
    live.policy.wired = true;
    live.start();
    ASSERT_TRUE(live.service.set_transport_enabled(live.owner, "wired", false));
    unsigned live_turns = 0;
    live.wireless = [&](const wr::WirelessKeep& keep) {
        live.policy.wired = true;  // re-enabled mid-session
        while (keep(live.service.state(), kWirelessA) && ++live_turns < 20) {}
        return 0;
    };
    live.step();
    EXPECT_EQ(live_turns, 20U);
    EXPECT_EQ(live.worker_starts, 0U);
}

TEST(ManagedSupervisor, AnyApprovedWirelessPhoneProjects) {
    Harness h;
    h.approve_wireless(9, kWirelessA);
    h.approve_wireless(10, kWirelessB);
    std::vector<bool> kept;
    h.wireless = [&](const wr::WirelessKeep& keep) {
        // The second phone is the one the helper observed and admitted.
        kept.push_back(keep(h.service.state(), std::nullopt));
        kept.push_back(keep(h.service.state(), kWirelessB));
        h.approved.erase(h.approved.begin());  // forgetting the first phone
        kept.push_back(keep(h.service.state(), kWirelessB));
        h.approved.erase(h.approved.begin());  // forgetting the admitted phone
        kept.push_back(keep(h.service.state(), kWirelessB));
        return 0;
    };
    h.start();
    h.step();
    EXPECT_EQ(kept, (std::vector<bool>{true, true, true, false}));
}

TEST(ManagedSupervisor, SpawnFailureBacksOffAndReportsRarely) {
    Harness h;
    h.approve_wired();
    h.attach();
    h.spawn_fails = true;
    h.start();
    ASSERT_TRUE(h.service.set_transport_enabled(h.owner, "wireless", false));
    const auto until = std::chrono::steady_clock::now() + 200ms;
    unsigned turns = 0;
    while (std::chrono::steady_clock::now() < until) {
        h.step();
        ++turns;
        std::this_thread::sleep_for(1ms);
    }
    EXPECT_GT(turns, 50U);
    // 10 ms doubling to a 40 ms cap within 200 ms: a handful, not one per turn.
    EXPECT_GE(h.reports.size(), 2U);
    EXPECT_LE(h.reports.size(), 9U);
}

// #347: a saved video profile the receiver no longer offers blocks every
// transport. The supervisor neither spawns a worker nor runs wireless, and it
// reports no transport fault, until the profile is offerable again.
TEST(ManagedSupervisor, UnavailableVideoProfileStartsNoSessionAndReportsNoTransportFault) {
    Harness h;
    h.approve_wired();
    h.attach();
    h.approve_wireless(8, kWirelessA);
    h.video_blocked = true;
    h.start();
    h.step(50);
    EXPECT_GE(h.video_gate_checks, 50U);
    EXPECT_EQ(h.worker_starts, 0U);
    EXPECT_EQ(h.wireless_runs, 0U);
    EXPECT_TRUE(h.reports.empty());
    EXPECT_EQ(h.service.state().projection, ipc::ProjectionState::projecting);

    h.video_blocked = false;
    h.step();
    EXPECT_EQ(h.worker_starts, 1U);
    EXPECT_TRUE(h.worker_running);
}

TEST(ManagedSupervisor, BackoffArbiterParksAndResetsOnANewRequest) {
    wr::TransportArbiter arbiter{wr::ArbitrationPolicy{}};
    const wr::WiredCandidate phone{{7}, "1-2"};
    auto now = wr::TransportArbiter::Clock::time_point{100s};
    for (int i = 0; i < 3; ++i) {
        ASSERT_TRUE(arbiter.wired_allowed(phone, now, true));
        arbiter.wired_started(phone, now);
        arbiter.wired_exited(now + 1s);
        now += 5s;
    }
    // Parked after 3 failures: yields to wireless before max_backoff (30 s),
    // but still allowed when wireless cannot run once normal backoff (4 s) elapsed.
    EXPECT_FALSE(arbiter.wired_allowed(phone, now, true));
    EXPECT_TRUE(arbiter.wired_allowed(phone, now, false)) << "no wireless to fall back to";
    // Bounded periodic re-probe opens at max_backoff (30 s) after the last failure.
    EXPECT_FALSE(arbiter.wired_allowed(phone, now + 25s, true));
    EXPECT_TRUE(arbiter.wired_allowed(phone, now + 26s, true));
    // A new StartProjection resets parked state immediately.
    arbiter.reset();
    EXPECT_TRUE(arbiter.wired_allowed(phone, now, true));

    // A healthy run clears the failures.
    arbiter.wired_started(phone, now);
    arbiter.wired_exited(now + 1s);
    arbiter.wired_started(phone, now + 2s);
    arbiter.wired_exited(now + 35s);
    EXPECT_EQ(arbiter.wired_failures(phone.phone), 0U);
}

TEST(ManagedSupervisor, ParkedWiredPhoneRecoversPeriodicallyWhenWirelessFailsOrIsUnreachable) {
    Harness h{wr::ArbitrationPolicy{}, /*fake_clock=*/true};
    h.approve_wired();
    h.approve_wireless(9, kWirelessA);
    h.attach();
    h.start();

    // Three short wired failures park the attached phone without unplugging it.
    // Backoffs between attempts 1->2 and 2->3 are 1 s and 2 s.
    for (unsigned attempt = 1; attempt <= 3; ++attempt) {
        h.step();
        ASSERT_EQ(h.worker_starts, attempt);
        h.fake_now += 1s;
        h.worker_running = false;
        h.step();
        if (attempt == 1) h.fake_now += 1s;
        if (attempt == 2) h.fake_now += 2s;
    }
    ASSERT_EQ(h.supervisor.arbiter().wired_failures({7}), 3U);

    // Phase 1: approved wireless phone keeps failing (e.g. audio setup error).
    h.wireless = [](const wr::WirelessKeep&) { return 3; };
    h.step();
    EXPECT_EQ(h.wireless_runs, 1U);
    EXPECT_EQ(h.worker_starts, 3U);

    // During the 30 s parked window, wireless retries after backoff but wired stays parked.
    h.fake_now += 10s;
    h.step();
    EXPECT_EQ(h.wireless_runs, 2U);
    EXPECT_EQ(h.worker_starts, 3U);

    h.fake_now += 15s;  // 25 s since 3rd wired failure (< 30 s max_backoff)
    h.step();
    EXPECT_EQ(h.wireless_runs, 3U);
    EXPECT_EQ(h.worker_starts, 3U);

    // At 30 s, the parked wired phone gets a bounded periodic re-probe.
    h.fake_now += 5s;
    h.step();
    EXPECT_EQ(h.worker_starts, 4U);
    EXPECT_EQ(h.policy.active_transport, ipc::ProjectionTransport::wired);

    // Suppose the 4th probe still fails; next probe is pushed out by another 30 s.
    h.fake_now += 1s;
    h.worker_running = false;
    h.step();
    ASSERT_EQ(h.supervisor.arbiter().wired_failures({7}), 4U);

    // Phase 2: approved wireless phone is unreachable / helper cannot admit (#244),
    // so wireless sits idle (`wireless_idle == true`).
    unsigned idle_checks = 0;
    h.wireless_idle = true;
    h.wireless = [&](const wr::WirelessKeep& keep) {
        while (keep(h.service.state(), std::nullopt)) {
            ++idle_checks;
            h.fake_now += 5s;
            if (idle_checks > 20) return 9;
        }
        return 0;
    };
    // Advance past wireless backoff (4 s after 3 failures) without reaching 30 s.
    h.fake_now += 5s;
    h.step();
    // Checks at 5s, 10s, 15s, 20s, 25s stay true; at 30s the parked probe ends the idle wait.
    EXPECT_EQ(idle_checks, 5U);
    EXPECT_EQ(h.worker_starts, 4U);

    // Next step starts the wired phone with NO replug; this time it stays healthy.
    h.step();
    EXPECT_EQ(h.worker_starts, 5U);
    EXPECT_TRUE(h.worker_running);
    EXPECT_EQ(h.policy.active_transport, ipc::ProjectionTransport::wired);

    // Running past healthy_run clears the failure count on eventual exit.
    h.fake_now += 35s;
    h.step();
    EXPECT_TRUE(h.worker_running);
    h.worker_running = false;
    h.step();
    EXPECT_EQ(h.supervisor.arbiter().wired_failures({7}), 0U);
}

TEST(ManagedSupervisor, LiveWirelessSessionNeverPreemptedByParkedWiredProbe) {
    Harness h{wr::ArbitrationPolicy{}, /*fake_clock=*/true};
    h.approve_wired();
    h.approve_wireless(9, kWirelessA);
    h.attach();
    h.start();

    // Park the attached wired phone after 3 short failures.
    for (unsigned attempt = 1; attempt <= 3; ++attempt) {
        h.step();
        ASSERT_EQ(h.worker_starts, attempt);
        h.fake_now += 1s;
        h.worker_running = false;
        h.step();
        if (attempt == 1) h.fake_now += 1s;
        if (attempt == 2) h.fake_now += 2s;
    }
    ASSERT_EQ(h.supervisor.arbiter().wired_failures({7}), 3U);

    // Wireless enters bootstrap and then a live session (`wireless_idle == false`).
    // Advancing well past the 30 s parked probe interval must never preempt it.
    std::vector<bool> kept;
    h.wireless_idle = false;
    h.wireless = [&](const wr::WirelessKeep& keep) {
        // Bootstrap in progress past 30 s: never preempted.
        h.fake_now += 35s;
        kept.push_back(keep(h.service.state(), std::nullopt));
        // Live admitted session past 60 s and 120 s: never preempted.
        h.fake_now += 30s;
        kept.push_back(keep(h.service.state(), kWirelessA));
        h.fake_now += 60s;
        kept.push_back(keep(h.service.state(), kWirelessA));
        return 0;
    };
    h.step();
    EXPECT_EQ(h.wireless_runs, 1U);
    EXPECT_EQ(kept, (std::vector<bool>{true, true, true}));
    EXPECT_EQ(h.worker_starts, 3U);

    // Once the live wireless session ends on its own, the parked wired phone may probe.
    h.step();
    EXPECT_EQ(h.worker_starts, 4U);
    EXPECT_EQ(h.policy.active_transport, ipc::ProjectionTransport::wired);
}

TEST(ManagedSupervisor, QuickWiredExitWithWirelessDisabledRetriesAfterBackoffAndKeepsVideo) {
    Harness h{wr::ArbitrationPolicy{}, /*fake_clock=*/true};
    h.approve_wired();
    h.attach();
    h.start();
    ASSERT_TRUE(h.service.set_transport_enabled(h.owner, "wireless", false));

    // First StartProjection starts the wired worker and accepts video promptly.
    h.step();
    EXPECT_EQ(h.worker_starts, 1U);
    EXPECT_EQ(h.video_accepts, 1U);
    EXPECT_EQ(h.video_releases, 0U);
    EXPECT_EQ(h.policy.active_transport, ipc::ProjectionTransport::wired);

    // Worker exits quickly (~1.4 s, e.g. USB reset/re-enumeration failure).
    // Projection stays requested and the accepted video socket is NOT closed.
    h.fake_now += 1400ms;
    h.worker_running = false;
    h.step();
    EXPECT_EQ(h.service.state().projection, ipc::ProjectionState::projecting);
    EXPECT_FALSE(h.policy.active_transport);
    EXPECT_EQ(h.video_releases, 0U);
    EXPECT_EQ(h.supervisor.arbiter().wired_failures({7}), 1U);

    // During the 1 s backoff, the supervisor keeps accepting video and does not
    // spawn early.
    h.fake_now += 500ms;
    h.step();
    EXPECT_EQ(h.worker_starts, 1U);
    EXPECT_GE(h.video_accepts, 2U);

    // At 1 s backoff, the second wired attempt launches automatically.
    h.fake_now += 500ms;
    h.step();
    EXPECT_EQ(h.worker_starts, 2U);
    EXPECT_EQ(h.policy.active_transport, ipc::ProjectionTransport::wired);

    // With wireless disabled, wired keeps retrying with exponential backoff
    // (2 s, then 4 s) and is never parked after 3 failures.
    h.fake_now += 1s;
    h.worker_running = false;
    h.step();
    h.fake_now += 2s;
    h.step();
    EXPECT_EQ(h.worker_starts, 3U);

    h.fake_now += 1s;
    h.worker_running = false;
    h.step();
    ASSERT_EQ(h.supervisor.arbiter().wired_failures({7}), 3U);
    h.fake_now += 3s;
    h.step();
    EXPECT_EQ(h.worker_starts, 3U);
    h.fake_now += 1s;
    h.step();
    EXPECT_EQ(h.worker_starts, 4U);
    EXPECT_EQ(h.video_releases, 0U);

    // A healthy run (>= 30 s) clears failures and still keeps the supervisor's
    // video connection open while projection remains requested.
    h.fake_now += 35s;
    h.worker_running = false;
    h.step();
    EXPECT_EQ(h.supervisor.arbiter().wired_failures({7}), 0U);
    EXPECT_EQ(h.video_releases, 0U);

    // StopProjection releases video and stops retrying.
    ASSERT_TRUE(h.service.stop_projection(h.owner));
    h.step();
    EXPECT_EQ(h.video_releases, 1U);
    EXPECT_EQ(h.worker_starts, 4U);
}

namespace {

struct VideoScratch final {
    VideoScratch() {
        char name[] = "/tmp/aa-sup-video-XXXXXX";
        if (const auto* directory = ::mkdtemp(name)) path = directory;
    }
    ~VideoScratch() {
        if (!path.empty()) {
            std::error_code error;
            std::filesystem::remove_all(path, error);
        }
    }
    std::filesystem::path path;
};

std::vector<std::byte> idr_au(std::uint8_t tag) {
    return {std::byte{0x00}, std::byte{0x00}, std::byte{0x00}, std::byte{0x01},
            std::byte{0x65}, std::byte{tag}};
}

std::vector<std::byte> delta_au(std::uint8_t tag) {
    return {std::byte{0x00}, std::byte{0x00}, std::byte{0x00}, std::byte{0x01},
            std::byte{0x41}, std::byte{tag}};
}

aa::core::Result<ipc::ReceiveStatus> recv_complete(ipc::VideoConsumer& consumer) {
    for (int i = 0; i < 64; ++i) {
        auto step = consumer.receive(aa::core::Milliseconds{2000});
        if (!step) return step;
        if (step.value() == ipc::ReceiveStatus::complete) return step;
    }
    return aa::Error{aa::ErrorCode::timeout};
}

// Connects a real VideoConsumer against the supervisor's real VideoServer by
// stepping the supervisor with a bounded wait that surfaces connector errors
// instead of spinning indefinitely on a failed handshake.
aa::core::Result<ipc::VideoConsumer> connect_via_supervisor(
    const ipc::VideoSocketPath& video_path, ipc::VideoServer& server,
    wr::ManagedVideoBroker& broker, const std::function<void()>& step_fn,
    aa::core::Milliseconds client_timeout = aa::core::Milliseconds{2000},
    std::chrono::milliseconds limit = 5s) {
    const auto before = broker.generation();
    aa::core::Result<ipc::VideoConsumer> consumer{aa::Error{aa::ErrorCode::timeout}};
    std::atomic<bool> connector_done{false};
    std::thread connector([&] {
        consumer = ipc::connect_video_consumer(
            video_path, {{}, ipc::current_uid(), client_timeout});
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
        step_fn();
    }
    if (broker.generation() == before) {
        step_fn();
    }
    connector.join();
    if (!consumer) return consumer;
    if (broker.generation() == before) return aa::Error{aa::ErrorCode::timeout};
    return consumer;
}

class NullAudioSink final : public aa::audio::detail::ObservedAudioSink {
public:
    aa::core::Result<void> write(const aa::audio::MixedChunk&) override { return {}; }
    aa::core::Result<void> drain(aa::core::Milliseconds) override { return {}; }
    [[nodiscard]] aa::audio::SinkProbeStats probe_stats() const override { return {}; }
    [[nodiscard]] aa::audio::RenderBarrierStats render_stats() const override { return {}; }
};

struct RealVideoHarness final {
    VideoScratch scratch{};
    ipc::VideoSocketPath video_path{
        (scratch.path / "android-auto-receiver" / "video.sock").string()};
    std::optional<ipc::VideoServer> server{};
    wr::ManagedVideoBroker broker{};
    ipc::test::FakePeerCredentials credentials{};
    ipc::test::RecordingEventSink events{};
    ipc::test::SequencePairingIds ids{};
    ipc::test::RecordingPhoneDirectory phones{};
    ipc::ProjectionPolicy policy{};
    ipc::ControlService service{{kUid}, {credentials, events, ids, phones, nullptr, {},
                                         [this] { return worker_running; }, &policy}};
    const ipc::BusName owner{":1.41"};
    const ipc::BusName name{"org.custom.Consumer"};

    std::vector<aa::trust::ApprovedPhone> approved{};
    std::vector<wr::WiredCandidate> attached{};
    bool worker_running{};
    unsigned worker_starts{};
    unsigned wireless_runs{};
    bool wireless_idle{true};
    wr::Supervisor::Clock::time_point fake_now{100s};
    std::optional<aa::wired_receiver::VideoOutlet> wired_outlet{};
    std::uint64_t wired_video_gen{0};
    std::function<int(const wr::WirelessKeep&)> wireless_fn{};
    wr::WirelessAudioLifecycle wireless_audio{};
    std::vector<std::pair<std::string, ErrorCode>> broker_errors{};
    wr::Supervisor supervisor;

    RealVideoHarness()
        : supervisor(wr::SupervisorPorts{
              [](aa::core::Milliseconds) -> aa::core::Result<void> { return {}; },
              [this]() -> ipc::ControlService& { return service; },
              policy,
              [this]() -> const std::vector<aa::trust::ApprovedPhone>& { return approved; },
              [this](const std::optional<wr::WiredCandidate>&) { return attached; },
              [this](const wr::WiredCandidate&) {
                  ++worker_starts;
                  worker_running = true;
                  wired_outlet.emplace([](const std::string&) {});
                  wired_video_gen = 0;
                  sync_wired();
                  return true;
              },
              [this] { return worker_running; },
              [this] {
                  worker_running = false;
                  wired_outlet.reset();
              },
              [] {},
              [this](const wr::WirelessKeep& keep, const std::optional<aa::trust::TransportIdentity>&) {
                  ++wireless_runs;
                  return wireless_fn ? wireless_fn(keep) : 0;
              },
              [this] { return wireless_idle; },
              [this] {
                  (void)broker.release_connection(server ? &*server : nullptr);
                  server.reset();
              },
              [] { return true; },
              [](const char*, ErrorCode) {},
              [this] { return fake_now; },
              [this] {
                  if (!server) return;
                  (void)broker.poll(*server);
                  sync_wired();
              },
              [this] {
                  (void)broker.release_connection(server ? &*server : nullptr);
                  wired_video_gen = broker.generation();
              },
              [this] { wireless_audio.reap(); },
          }, wr::ArbitrationPolicy{}) {
        credentials.add_connection(owner, kUid);
        credentials.set_owner(name, owner);
        broker.set_error_reporter([this](const char* what, ErrorCode code) {
            broker_errors.emplace_back(what, code);
            service.emit_diagnostic(ipc::DiagnosticSeverity::error,
                                    "video_consumer_setup_failed",
                                    service.registered_consumer().value);
        });
        policy.check_ready = [this]() -> aa::core::Result<void> {
            if (!server) {
                auto opened = ipc::VideoServer::listen(
                    video_path, {{}, ipc::current_uid(), /*prepare_shared_state=*/true});
                if (!opened) return opened.error();
                server.emplace(std::move(opened.value()));
            }
            return {};
        };
        policy.before_start_projection = [this]() -> aa::core::Result<void> {
            auto released = broker.release_connection(server ? &*server : nullptr);
            wired_video_gen = broker.generation();
            return released;
        };
    }

    void sync_wired() {
        if (!worker_running || !wired_outlet) return;
        const auto gen = broker.generation();
        if (gen == wired_video_gen) return;
        if (broker.has_connection()) {
            auto borrowed = broker.borrow();
            if (borrowed) {
                wired_outlet->install(std::move(borrowed.value()));
                wired_video_gen = gen;
            }
        } else {
            wired_outlet->clear_producer();
            wired_video_gen = gen;
        }
    }

    void start() {
        ASSERT_TRUE(service.register_consumer(owner, name));
        ASSERT_TRUE(service.set_projection_mode(owner, "projection_ready"));
        ASSERT_TRUE(service.start_projection(owner));
    }

    void step() { EXPECT_FALSE(supervisor.step(aa::core::Milliseconds{0}).has_value()); }

    void exit_wired() {
        worker_running = false;
        wired_outlet.reset();  // closes borrowed VideoProducer without SHUT_WR
    }
};

} // namespace

// Review of #496: ConfirmScreenRetired is the first bus call after the wired
// worker ended. The old connection is closed by then and never activated again.
TEST(ManagedRestart, AConfirmInTheNextCycleNeverRevivesTheOldVideoConnection) {
    enum class End { restart, worker_exit, restart_with_waiting_connection };
    for (const auto end : {End::restart, End::worker_exit, End::restart_with_waiting_connection}) {
        SCOPED_TRACE(static_cast<int>(end));
        VideoScratch scratch;
        const ipc::VideoSocketPath path{(scratch.path / "android-auto-receiver" / "video.sock").string()};
        auto server = ipc::VideoServer::listen(path, {{}, ipc::current_uid(), true});
        ASSERT_TRUE(server);
        wr::ManagedVideoBroker broker;
        Harness h{fast_policy(), true, kManaged};
        prepare_managed(h);
        h.attach();
        h.on_service_video = [&] {
            (void)broker.poll(server.value());
            wr::sync_managed_video_broker(broker, h.service, h.worker_running);
        };
        const auto grant = h.service.grant_resource(h.owner, 42, "screen", 0, 0, {});
        ASSERT_TRUE(grant);
        ASSERT_TRUE(h.service.start_session(h.owner, 42, "wired", {7}));
        h.step();
        auto old = connect_via_supervisor(path, server.value(), broker, [&] { h.step(); });
        ASSERT_TRUE(old);
        h.step();
        ASSERT_TRUE(h.service.screen_gate_open());
        const auto attachment = broker.active_attachment();

        std::optional<ipc::VideoConsumer> next;
        if (end == End::restart_with_waiting_connection) {
            auto waiting = connect_via_supervisor(path, server.value(), broker, [&] { h.step(); });
            ASSERT_TRUE(waiting);
            next.emplace(std::move(waiting.value()));
            ASSERT_TRUE(broker.has_waiting_connection());
        }
        if (end == End::worker_exit) {
            h.worker_running = false;
        } else {
            ASSERT_TRUE(h.supervisor.request_restart());
        }
        h.step();
        ASSERT_FALSE(h.worker_running);
        EXPECT_FALSE(broker.has_connection());
        EXPECT_FALSE(h.service.screen_gate_open());
        const auto closed = old.value().receive(aa::core::Milliseconds{0});
        ASSERT_FALSE(closed);
        EXPECT_EQ(closed.error().code(), ErrorCode::transport_closed);

        h.on_cycle = [&] {
            EXPECT_TRUE(h.service.confirm_screen_retired(h.owner, 42, grant.value(), attachment));
            h.on_cycle = {};
        };
        h.step();
        if (end == End::worker_exit) {
            ASSERT_TRUE(h.service.start_session(h.owner, 42, "wired", {7}));
        }
        h.step(2);
        EXPECT_EQ(h.worker_starts, 2U);
        EXPECT_TRUE(h.worker_running);
        // Only a new connection reaches the new worker.
        EXPECT_EQ(broker.has_connection(), next.has_value());
        EXPECT_EQ(h.service.screen_gate_open(), next.has_value());
        EXPECT_NE(broker.active_attachment(), attachment);
    }
}

TEST(ManagedSupervisor, LateConnectSurvivesFailedFirstWiredWorkerAndDeliversSecondWorkerIdr) {
    RealVideoHarness h;
    h.approved.push_back({{7}, kWiredIdentity, aa::trust::IdentityStrength::serial_backed});
    h.attached = {{{7}, "1-2"}};
    h.start();
    ASSERT_TRUE(h.service.set_transport_enabled(h.owner, "wireless", false));

    // Step 1 spawns worker 1 BEFORE the display connects to video.sock (P1-1).
    h.step();
    ASSERT_EQ(h.worker_starts, 1U);
    ASSERT_TRUE(h.worker_running);
    ASSERT_FALSE(h.broker.has_connection());

    // Display connects while worker 1 is running; supervisor owns the socket.
    auto consumer = connect_via_supervisor(h.video_path, *h.server, h.broker, [&] { h.step(); });
    ASSERT_TRUE(consumer);
    ASSERT_TRUE(h.broker.has_connection());

    // Worker 1 fails USB startup after 1.4 s without sending frames.
    h.fake_now += 1400ms;
    h.exit_wired();
    h.step();
    ASSERT_EQ(h.supervisor.arbiter().wired_failures({7}), 1U);
    EXPECT_TRUE(h.broker.has_connection());

    // After 1 s backoff, worker 2 spawns, borrows the original connection, and
    // sends an IDR that arrives on the original VideoConsumer.
    h.fake_now += 1s;
    h.step();
    ASSERT_EQ(h.worker_starts, 2U);
    aa::protocol::MessageHeader hdr{};
    hdr.timestamp = aa::core::Nanoseconds{1'000'000};
    ASSERT_TRUE(h.wired_outlet->on_message({hdr, idr_au(0x51)}));

    ASSERT_TRUE(recv_complete(consumer.value()));
    EXPECT_EQ(consumer.value().access_unit().frame, 1U);
    EXPECT_EQ(consumer.value().access_unit().payload.back(), 0x51U);
    EXPECT_EQ(consumer.value().rejected(), 0U);
}

TEST(ManagedSupervisor, ShortStreamingWiredHandsOffToRetryAndWirelessWithMonotonicIds) {
    RealVideoHarness h;
    h.approved.push_back({{7}, kWiredIdentity, aa::trust::IdentityStrength::serial_backed});
    h.approved.push_back({{9}, kWirelessA, aa::trust::IdentityStrength::serial_backed});
    h.attached = {{{7}, "1-2"}};
    h.start();

    // Pre-connect consumer, then start worker 1.
    auto consumer = connect_via_supervisor(h.video_path, *h.server, h.broker, [&] {
        (void)h.broker.poll(*h.server);
    });
    ASSERT_TRUE(consumer);

    // Worker 1 sends a real IDR + delta, then exits within 30 s.
    h.step();
    ASSERT_EQ(h.worker_starts, 1U);
    aa::protocol::MessageHeader hdr{};
    hdr.timestamp = aa::core::Nanoseconds{1'000'000};
    ASSERT_TRUE(h.wired_outlet->on_message({hdr, idr_au(0x11)}));
    hdr.timestamp = aa::core::Nanoseconds{34'000'000};
    ASSERT_TRUE(h.wired_outlet->on_message({hdr, delta_au(0x12)}));
    h.fake_now += 2s;
    h.exit_wired();
    h.step();

    ASSERT_TRUE(recv_complete(consumer.value()));
    const auto f1 = consumer.value().access_unit().frame;
    const auto s1 = consumer.value().access_unit().sequence;
    EXPECT_EQ(consumer.value().access_unit().payload.back(), 0x11U);
    ASSERT_TRUE(recv_complete(consumer.value()));
    const auto f2 = consumer.value().access_unit().frame;
    const auto s2 = consumer.value().access_unit().sequence;
    EXPECT_GT(f2, f1);
    EXPECT_GT(s2, s1);

    // During backoff, wireless runs and borrows the SAME connection via a fresh
    // VideoOutlet, sending an IDR with monotonic frame/sequence and 0 rejects.
    h.wireless_fn = [&](const wr::WirelessKeep&) {
        aa::wired_receiver::VideoOutlet wireless_outlet{[](const std::string&) {}};
        auto borrowed = h.broker.borrow();
        EXPECT_TRUE(borrowed);
        if (borrowed) {
            wireless_outlet.install(std::move(borrowed.value()));
            aa::protocol::MessageHeader whdr{};
            whdr.timestamp = aa::core::Nanoseconds{200'000'000};
            EXPECT_TRUE(wireless_outlet.on_message({whdr, idr_au(0x22)}));
        }
        wireless_outlet.close();  // borrowed close: must NOT send SHUT_WR
        return 0;
    };
    h.step();
    ASSERT_EQ(h.wireless_runs, 1U);

    ASSERT_TRUE(recv_complete(consumer.value()));
    const auto f3 = consumer.value().access_unit().frame;
    const auto s3 = consumer.value().access_unit().sequence;
    EXPECT_GT(f3, f2);
    EXPECT_GT(s3, s2);
    EXPECT_EQ(consumer.value().access_unit().payload.back(), 0x22U);
    EXPECT_EQ(consumer.value().rejected(), 0U);

    // Backoff expires: wired worker 2 borrows the SAME connection and sends IDR.
    h.fake_now += 1s;
    h.step();
    ASSERT_EQ(h.worker_starts, 2U);
    hdr.timestamp = aa::core::Nanoseconds{400'000'000};
    ASSERT_TRUE(h.wired_outlet->on_message({hdr, idr_au(0x33)}));

    ASSERT_TRUE(recv_complete(consumer.value()));
    EXPECT_GT(consumer.value().access_unit().frame, f3);
    EXPECT_GT(consumer.value().access_unit().sequence, s3);
    EXPECT_EQ(consumer.value().access_unit().payload.back(), 0x33U);
    EXPECT_EQ(consumer.value().rejected(), 0U);

    // StopProjection sends SHUT_WR -> consumer sees clean EOF.
    ASSERT_TRUE(h.service.stop_projection(h.owner));
    h.step();
    const auto eof = consumer.value().receive(aa::core::Milliseconds{500});
    ASSERT_FALSE(eof);
    EXPECT_EQ(eof.error().code(), ErrorCode::transport_closed);
}

TEST(ManagedSupervisor, ConsumerDisconnectAndReconnectReplacedUnderOneRegistration) {
    RealVideoHarness h;
    h.approved.push_back({{7}, kWiredIdentity, aa::trust::IdentityStrength::serial_backed});
    h.attached = {{{7}, "1-2"}};
    h.start();
    ASSERT_TRUE(h.service.set_transport_enabled(h.owner, "wireless", false));

    h.step();
    ASSERT_EQ(h.worker_starts, 1U);

    auto consumer1 = connect_via_supervisor(h.video_path, *h.server, h.broker, [&] { h.step(); });
    ASSERT_TRUE(consumer1);
    aa::protocol::MessageHeader hdr{};
    hdr.timestamp = aa::core::Nanoseconds{1'000'000};
    ASSERT_TRUE(h.wired_outlet->on_message({hdr, idr_au(0x61)}));
    ASSERT_TRUE(recv_complete(consumer1.value()));
    EXPECT_EQ(consumer1.value().access_unit().payload.back(), 0x61U);

    // Consumer 1 disconnects while the D-Bus registration stays live.
    consumer1.value().close();
    h.step();
    EXPECT_FALSE(h.broker.has_connection());

    // Consumer 2 reconnects under the same registration; supervisor detects the
    // new peer and forwards it to the running worker (and future retries).
    auto consumer2 = connect_via_supervisor(h.video_path, *h.server, h.broker, [&] { h.step(); });
    ASSERT_TRUE(consumer2);
    ASSERT_TRUE(h.broker.has_connection());

    hdr.timestamp = aa::core::Nanoseconds{100'000'000};
    ASSERT_TRUE(h.wired_outlet->on_message({hdr, idr_au(0x62)}));
    ASSERT_TRUE(recv_complete(consumer2.value()));
    EXPECT_EQ(consumer2.value().access_unit().payload.back(), 0x62U);
    EXPECT_EQ(consumer2.value().rejected(), 0U);
}

TEST(ManagedSupervisor, IdleWirelessPreemptionAndAudioFailurePreserveConsumerForWired) {
    RealVideoHarness h;
    h.approved.push_back({{7}, kWiredIdentity, aa::trust::IdentityStrength::serial_backed});
    h.approved.push_back({{9}, kWirelessA, aa::trust::IdentityStrength::serial_backed});
    h.start();

    // Consumer connects while wireless is about to wait (no wired phone yet).
    auto consumer = connect_via_supervisor(h.video_path, *h.server, h.broker, [&] {
        (void)h.broker.poll(*h.server);
    });
    ASSERT_TRUE(consumer);

    // First wireless run simulates audio-router startup failure (exit 3) before
    // installing a producer: consumer connection must stay alive.
    h.wireless_fn = [&](const wr::WirelessKeep&) { return 3; };
    h.step();
    ASSERT_EQ(h.wireless_runs, 1U);
    EXPECT_TRUE(h.broker.has_connection());

    // Second wireless run borrows the connection while idle, then a wired phone
    // is plugged in and preempts idle wireless.
    h.fake_now += 1s;
    h.wireless_idle = true;
    h.wireless_fn = [&](const wr::WirelessKeep& keep) {
        aa::wired_receiver::VideoOutlet wireless_outlet{[](const std::string&) {}};
        auto borrowed = h.broker.borrow();
        EXPECT_TRUE(borrowed);
        if (borrowed) wireless_outlet.install(std::move(borrowed.value()));
        EXPECT_TRUE(keep(h.service.state(), std::nullopt));
        h.attached = {{{7}, "1-2"}};  // wired phone plugged in!
        h.fake_now += 250ms;          // advance past ArbitrationPolicy::scan_interval
        EXPECT_FALSE(keep(h.service.state(), std::nullopt));
        wireless_outlet.close();  // borrowed close: must NOT send SHUT_WR
        return 0;
    };
    h.step();
    ASSERT_EQ(h.wireless_runs, 2U);
    EXPECT_TRUE(h.broker.has_connection());

    // Next step starts the wired worker, which borrows the original connection
    // and delivers the first IDR to the original VideoConsumer.
    h.step();
    ASSERT_EQ(h.worker_starts, 1U);
    aa::protocol::MessageHeader hdr{};
    hdr.timestamp = aa::core::Nanoseconds{1'000'000};
    ASSERT_TRUE(h.wired_outlet->on_message({hdr, idr_au(0x77)}));

    ASSERT_TRUE(recv_complete(consumer.value()));
    EXPECT_EQ(consumer.value().access_unit().payload.back(), 0x77U);
    EXPECT_EQ(consumer.value().rejected(), 0U);
}

TEST(ManagedSupervisor, ReplacingStillOpenConsumerRetiresOldProducerWithoutSessionError) {
    RealVideoHarness h;
    h.approved.push_back({{7}, kWiredIdentity, aa::trust::IdentityStrength::serial_backed});
    h.attached = {{{7}, "1-2"}};
    h.start();
    ASSERT_TRUE(h.service.set_transport_enabled(h.owner, "wireless", false));

    h.step();
    ASSERT_EQ(h.worker_starts, 1U);

    // Consumer 1 connects, receives an IDR, and stays OPEN.
    auto consumer1 = connect_via_supervisor(h.video_path, *h.server, h.broker, [&] { h.step(); });
    ASSERT_TRUE(consumer1);
    aa::protocol::MessageHeader hdr{};
    hdr.timestamp = aa::core::Nanoseconds{1'000'000};
    ASSERT_TRUE(h.wired_outlet->on_message({hdr, idr_au(0x81)}));
    ASSERT_TRUE(recv_complete(consumer1.value()));
    EXPECT_EQ(consumer1.value().access_unit().payload.back(), 0x81U);

    // Consumer 2 completes AAL1 in the broker while Consumer 1 is STILL OPEN,
    // and we deliberately DO NOT sync/install Consumer 2 into wired_outlet yet
    // (reproducing both the wired SCM_RIGHTS handoff gap and wireless's
    // outbound_in_progress() deferred-install window).
    auto consumer2 = connect_via_supervisor(h.video_path, *h.server, h.broker, [&] {
        (void)h.broker.poll(*h.server);
    });
    ASSERT_TRUE(consumer2);

    // A frame sent on the superseded outlet before install is applied must
    // return success (cleanly retiring the old producer) instead of failing the
    // active phone session with transport_io.
    hdr.timestamp = aa::core::Nanoseconds{34'000'000};
    const auto gap_send = h.wired_outlet->on_message({hdr, idr_au(0x82)});
    EXPECT_TRUE(gap_send) << "superseded send failed active session";

    // Consumer 1 sees clean EOF on its still-open socket.
    const auto eof = consumer1.value().receive(aa::core::Milliseconds{500});
    ASSERT_FALSE(eof);
    EXPECT_EQ(eof.error().code(), ErrorCode::transport_closed);

    // Once the worker installs Consumer 2, frames flow cleanly with 0 rejects.
    h.sync_wired();
    hdr.timestamp = aa::core::Nanoseconds{67'000'000};
    ASSERT_TRUE(h.wired_outlet->on_message({hdr, idr_au(0x83)}));
    ASSERT_TRUE(recv_complete(consumer2.value()));
    EXPECT_EQ(consumer2.value().access_unit().payload.back(), 0x83U);
    EXPECT_EQ(consumer2.value().rejected(), 0U);
}

TEST(ManagedSupervisor, QueuedConnectionBeforeStopProjectionCannotCrossIntoNextRequest) {
    RealVideoHarness h;
    h.approved.push_back({{7}, kWiredIdentity, aa::trust::IdentityStrength::serial_backed});
    h.attached = {{{7}, "1-2"}};
    h.start();
    ASSERT_TRUE(h.service.set_transport_enabled(h.owner, "wireless", false));
    h.step();
    ASSERT_EQ(h.worker_starts, 1U);

    // Queue a raw client in the listener backlog BEFORE StopProjection and
    // BEFORE the broker polls/accepts it.
    const int stale_fd = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    ASSERT_GE(stale_fd, 0);
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    ASSERT_LT(h.video_path.value.size(), sizeof(addr.sun_path));
    std::memcpy(addr.sun_path, h.video_path.value.c_str(), h.video_path.value.size() + 1);
    ASSERT_EQ(::connect(stale_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)), 0);

    // Stop projection, unregister Consumer 1, register Consumer 2, and start a
    // fresh projection request (test both stop-step and request-boundary drain).
    ASSERT_TRUE(h.service.stop_projection(h.owner));
    h.step();
    ASSERT_FALSE(h.broker.has_connection());
    ASSERT_TRUE(h.service.unregister_consumer(h.owner));
    h.step();

    // Queue a SECOND stale client right before the new consumer registers and
    // calls StartProjection (without an intermediate supervisor step) to verify
    // the pre-StartProjection boundary drain as well.
    const int stale_fd2 = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    ASSERT_GE(stale_fd2, 0);
    ASSERT_EQ(::connect(stale_fd2, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)), 0);

    const ipc::BusName owner2{":1.42"};
    const ipc::BusName name2{"org.custom.ConsumerTwo"};
    h.credentials.add_connection(owner2, kUid);
    h.credentials.set_owner(name2, owner2);
    ASSERT_TRUE(h.service.register_consumer(owner2, name2));
    ASSERT_TRUE(h.service.start_projection(owner2));

    // Neither stale socket received AAL1 or survived into the new request.
    // Use bounded poll deadlines so a drain regression fails cleanly instead of hanging.
    const auto expect_eof_within = [](int fd) {
        pollfd pfd{fd, POLLIN, 0};
        ASSERT_EQ(::poll(&pfd, 1, 500), 1);
        std::array<std::uint8_t, ipc::kLimitsRecordBytes> rx{};
        EXPECT_EQ(::recv(fd, rx.data(), rx.size(), MSG_DONTWAIT), 0);
    };
    expect_eof_within(stale_fd);
    expect_eof_within(stale_fd2);
    ::close(stale_fd);
    ::close(stale_fd2);

    h.step();
    EXPECT_FALSE(h.broker.has_connection());

    // The new registration's legitimate client connects cleanly and gets video.
    auto fresh_consumer =
        connect_via_supervisor(h.video_path, *h.server, h.broker, [&] { h.step(); });
    ASSERT_TRUE(fresh_consumer);
    aa::protocol::MessageHeader hdr{};
    hdr.timestamp = aa::core::Nanoseconds{1'000'000};
    ASSERT_TRUE(h.wired_outlet->on_message({hdr, idr_au(0x91)}));
    ASSERT_TRUE(recv_complete(fresh_consumer.value()));
    EXPECT_EQ(fresh_consumer.value().access_unit().payload.back(), 0x91U);
    EXPECT_EQ(fresh_consumer.value().rejected(), 0U);
}

TEST(ManagedSupervisor, WirelessStartupServicesBrokerAndControlBusWhileAudioOpens) {
    RealVideoHarness h;
    h.approved.push_back({{9}, kWirelessA, aa::trust::IdentityStrength::serial_backed});
    h.start();
    ASSERT_TRUE(h.service.set_transport_enabled(h.owner, "wired", false));

    // Gate AudioRenderWorker's OpenRouter callback so audio initialization stays
    // pending while the consumer connects and performs a real AAL1 exchange.
    std::mutex gate_mu;
    std::condition_variable gate_cv;
    bool open_entered = false;
    bool release_open = false;
    bool broker_installed = false;
    const auto open_router =
        [&](const aa::audio::RouterConfig& config) -> aa::core::Result<aa::audio::AudioRouter> {
        {
            std::unique_lock lock(gate_mu);
            open_entered = true;
            gate_cv.notify_all();
            gate_cv.wait_for(lock, 5s, [&] { return release_open; });
        }
        return aa::audio::detail::open_router_with_sink_for_test(
            config, std::make_unique<NullAudioSink>());
    };

    std::atomic<unsigned> bus_cycles{0};
    std::atomic<bool> running_flag{true};
    wr::WirelessAudioStartupResult startup{};
    std::thread startup_thread;
    struct ThreadGuard {
        std::mutex& mu;
        std::condition_variable& cv;
        bool& release;
        std::atomic<bool>& running;
        std::thread& thread;
        wr::WirelessAudioLifecycle& lifecycle;
        ~ThreadGuard() {
            running.store(false);
            {
                std::lock_guard lock(mu);
                release = true;
            }
            cv.notify_all();
            if (thread.joinable()) thread.join();
            lifecycle.drain_all();
        }
    } guard{gate_mu, gate_cv, release_open, running_flag, startup_thread, h.wireless_audio};

    startup_thread = std::thread([&] {
        startup = wr::start_wireless_audio_ready(
            h.wireless_audio,
            [&] {
                return std::make_unique<aa::audio::AudioRenderWorker>(
                    aa::audio::pcm_router_config(), aa::audio::AudioTelemetryCallbacks{}, open_router);
            },
            [&](aa::core::Milliseconds) -> aa::core::Result<void> {
                bus_cycles.fetch_add(1, std::memory_order_relaxed);
                if (h.broker.has_connection()) {
                    std::lock_guard lock(gate_mu);
                    broker_installed = true;
                    gate_cv.notify_all();
                }
                return {};
            },
            [&] { return h.service.state(); },
            *h.server, &h.broker,
            [&](ipc::StateSnapshot current, const std::optional<aa::trust::TransportIdentity>&) {
                return current.projection == ipc::ProjectionState::projecting;
            },
            std::chrono::steady_clock::now() + 5s,
            running_flag);
    });

    {
        std::unique_lock lock(gate_mu);
        ASSERT_TRUE(gate_cv.wait_for(lock, 3s, [&] { return open_entered; }));
    }
    // AAL1 can complete before installation. Read the checkpoint published
    // by the startup thread while the audio gate is still closed.
    auto consumer = ipc::connect_video_consumer(
        h.video_path, {{}, ipc::current_uid(), aa::core::Milliseconds{1500}});
    ASSERT_TRUE(consumer) << "AAL1 handshake blocked by pending audio initialization";
    {
        std::unique_lock lock(gate_mu);
        ASSERT_TRUE(gate_cv.wait_for(lock, 2s, [&] { return broker_installed; }));
        release_open = true;
    }
    gate_cv.notify_all();
    startup_thread.join();

    EXPECT_TRUE(h.broker.has_connection());
    EXPECT_GT(bus_cycles.load(std::memory_order_relaxed), 0U);
    ASSERT_FALSE(startup.stopped);
    ASSERT_FALSE(startup.bus_error.has_value());
    ASSERT_TRUE(startup.opened.has_value());
    ASSERT_TRUE(startup.opened->has_value());
    ASSERT_TRUE(startup.worker);

    aa::wired_receiver::VideoOutlet wireless_outlet{[](const std::string&) {}};
    auto borrowed = h.broker.borrow();
    ASSERT_TRUE(borrowed);
    wireless_outlet.install(std::move(borrowed.value()));
    aa::protocol::MessageHeader hdr{};
    hdr.timestamp = aa::core::Nanoseconds{1'000'000};
    ASSERT_TRUE(wireless_outlet.on_message({hdr, idr_au(0xA5)}));
    ASSERT_TRUE(recv_complete(consumer.value()));
    EXPECT_EQ(consumer.value().access_unit().payload.back(), 0xA5U);
    EXPECT_EQ(consumer.value().rejected(), 0U);
    wireless_outlet.close();
}

namespace {

struct SupervisorFdBudgetGuard final {
    rlimit saved{};
    bool active{false};
    std::vector<int> fillers{};

    bool engage(std::size_t free_slots) {
        if (::getrlimit(RLIMIT_NOFILE, &saved) != 0) return false;
        int max_fd = 2;
        if (DIR* dir = ::opendir("/proc/self/fd")) {
            while (const dirent* ent = ::readdir(dir)) {
                char* end = nullptr;
                const long val = std::strtol(ent->d_name, &end, 10);
                if (end != ent->d_name && *end == '\0' && val > max_fd && val <= INT_MAX) {
                    max_fd = static_cast<int>(val);
                }
            }
            ::closedir(dir);
        }
        const int devnull = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
        if (devnull < 0) return false;
        fillers.push_back(devnull);
        if (devnull > max_fd) max_fd = devnull;
        const rlim_t target =
            static_cast<rlim_t>(max_fd + 2) + static_cast<rlim_t>(free_slots);
        if (target >= saved.rlim_cur) {
            release();
            return false;
        }
        rlimit lowered = saved;
        lowered.rlim_cur = target;
        if (::setrlimit(RLIMIT_NOFILE, &lowered) != 0) {
            release();
            return false;
        }
        active = true;
        for (;;) {
            const int dup_fd = ::fcntl(devnull, F_DUPFD_CLOEXEC, 0);
            if (dup_fd < 0) break;
            fillers.push_back(dup_fd);
        }
        for (std::size_t i = 0; i < free_slots && !fillers.empty(); ++i) {
            ::close(fillers.back());
            fillers.pop_back();
        }
        return true;
    }

    void release() noexcept {
        for (const int fd : fillers) {
            ::close(fd);
        }
        fillers.clear();
        if (active) {
            (void)::setrlimit(RLIMIT_NOFILE, &saved);
            active = false;
        }
    }

    ~SupervisorFdBudgetGuard() { release(); }
};

} // namespace

TEST(ManagedSupervisor, WiredPreemptionDuringBlockedWirelessAudioOpenDoesNotStallDisplayHandshake) {
    RealVideoHarness h;
    h.approved.push_back({{7}, kWiredIdentity, aa::trust::IdentityStrength::serial_backed});
    h.approved.push_back({{9}, kWirelessA, aa::trust::IdentityStrength::serial_backed});
    h.start();

    std::mutex gate_mu;
    std::condition_variable gate_cv;
    bool open_entered = false;
    bool release_open = false;
    bool attach_wired = false;
    std::atomic<bool> running_flag{true};

    struct OpenReleaseGuard {
        std::mutex& mu;
        std::condition_variable& cv;
        bool& release;
        wr::WirelessAudioLifecycle& lifecycle;
        ~OpenReleaseGuard() {
            {
                std::lock_guard lock(mu);
                release = true;
            }
            cv.notify_all();
            lifecycle.drain_all();
        }
    } guard{gate_mu, gate_cv, release_open, h.wireless_audio};

    h.wireless_fn = [&](const wr::WirelessKeep& keep) -> int {
        auto startup = wr::start_wireless_audio_ready(
            h.wireless_audio,
            [&] {
                return std::make_unique<aa::audio::AudioRenderWorker>(
                    aa::audio::pcm_router_config(), aa::audio::AudioTelemetryCallbacks{},
                    [&](const aa::audio::RouterConfig& config)
                        -> aa::core::Result<aa::audio::AudioRouter> {
                        {
                            std::unique_lock lock(gate_mu);
                            open_entered = true;
                            gate_cv.notify_all();
                            gate_cv.wait_for(lock, 5s, [&] { return release_open; });
                        }
                        return aa::audio::detail::open_router_with_sink_for_test(
                            config, std::make_unique<NullAudioSink>());
                    });
            },
            [&](aa::core::Milliseconds) -> aa::core::Result<void> {
                std::unique_lock lock(gate_mu);
                if (open_entered && !attach_wired) {
                    // Simulate an approved wired phone appearing while audio
                    // router open is still blocked on its background thread.
                    attach_wired = true;
                    h.attached = {{{7}, "1-2"}};
                    h.fake_now += 1s;
                }
                return {};
            },
            [&] { return h.service.state(); },
            *h.server, &h.broker, keep,
            std::chrono::steady_clock::now() + 5s, running_flag);
        return startup.bus_error ? 1 : 0;
    };

    // Supervisor starts wireless, observes wired phone mid-open, and MUST yield
    // immediately without joining the blocked audio open thread.
    const auto yield_start = std::chrono::steady_clock::now();
    h.step();
    const auto yield_elapsed = std::chrono::steady_clock::now() - yield_start;
    EXPECT_EQ(h.wireless_runs, 1U);
    EXPECT_LT(yield_elapsed, 1000ms) << "wireless preemption stalled in audio worker destructor";
    EXPECT_TRUE(h.wireless_audio.has_retiring());

    // While the retired wireless audio open is STILL blocked, supervisor starts
    // wired and completes a real display AAL1 handshake well within the 2 s budget.
    h.step();
    EXPECT_EQ(h.worker_starts, 1U);
    EXPECT_EQ(h.policy.active_transport, ipc::ProjectionTransport::wired);
    auto consumer = connect_via_supervisor(
        h.video_path, *h.server, h.broker, [&] { h.step(); }, aa::core::Milliseconds{1500});
    ASSERT_TRUE(consumer) << "display AAL1 handshake stalled during wired preemption";
    aa::protocol::MessageHeader hdr{};
    hdr.timestamp = aa::core::Nanoseconds{1'000'000};
    ASSERT_TRUE(h.wired_outlet->on_message({hdr, idr_au(0xC3)}));
    ASSERT_TRUE(recv_complete(consumer.value()));
    EXPECT_EQ(consumer.value().access_unit().payload.back(), 0xC3U);
    EXPECT_EQ(consumer.value().rejected(), 0U);
    EXPECT_TRUE(h.wireless_audio.has_retiring());

    // Release the blocked audio open and verify supervisor steps reap it cleanly.
    {
        std::lock_guard lock(gate_mu);
        release_open = true;
    }
    gate_cv.notify_all();
    ASSERT_TRUE(h.wireless_audio.wait_one_for(3s));
    h.step();
    EXPECT_FALSE(h.wireless_audio.has_retiring());
}

TEST(ManagedSupervisor, StopAndRestartDuringBlockedWirelessAudioOpenDoesNotStallNextStart) {
    RealVideoHarness h;
    h.approved.push_back({{9}, kWirelessA, aa::trust::IdentityStrength::serial_backed});
    h.start();
    ASSERT_TRUE(h.service.set_transport_enabled(h.owner, "wired", false));

    std::mutex gate_mu;
    std::condition_variable gate_cv;
    unsigned open_calls = 0;
    bool first_open_entered = false;
    bool release_first_open = false;
    bool stopped_during_first_open = false;
    std::atomic<bool> running_flag{true};

    struct OpenReleaseGuard {
        std::mutex& mu;
        std::condition_variable& cv;
        bool& release;
        wr::WirelessAudioLifecycle& lifecycle;
        ~OpenReleaseGuard() {
            {
                std::lock_guard lock(mu);
                release = true;
            }
            cv.notify_all();
            lifecycle.drain_all();
        }
    } guard{gate_mu, gate_cv, release_first_open, h.wireless_audio};

    h.wireless_fn = [&](const wr::WirelessKeep& keep) -> int {
        auto startup = wr::start_wireless_audio_ready(
            h.wireless_audio,
            [&] {
                return std::make_unique<aa::audio::AudioRenderWorker>(
                    aa::audio::pcm_router_config(), aa::audio::AudioTelemetryCallbacks{},
                    [&](const aa::audio::RouterConfig& config)
                        -> aa::core::Result<aa::audio::AudioRouter> {
                        unsigned call = 0;
                        {
                            std::unique_lock lock(gate_mu);
                            call = ++open_calls;
                            if (call == 1) {
                                first_open_entered = true;
                                gate_cv.notify_all();
                                gate_cv.wait_for(lock, 5s, [&] { return release_first_open; });
                            }
                        }
                        return aa::audio::detail::open_router_with_sink_for_test(
                            config, std::make_unique<NullAudioSink>());
                    });
            },
            [&](aa::core::Milliseconds) -> aa::core::Result<void> {
                std::unique_lock lock(gate_mu);
                if (first_open_entered && !stopped_during_first_open) {
                    stopped_during_first_open = true;
                    lock.unlock();
                    EXPECT_TRUE(h.service.stop_projection(h.owner));
                }
                return {};
            },
            [&] { return h.service.state(); },
            *h.server, &h.broker, keep,
            std::chrono::steady_clock::now() + 5s, running_flag);
        return startup.bus_error ? 1 : 0;
    };

    // First wireless attempt enters blocked audio open, receives StopProjection
    // on the control bus, and MUST return immediately without joining.
    const auto stop_start = std::chrono::steady_clock::now();
    h.step();
    const auto stop_elapsed = std::chrono::steady_clock::now() - stop_start;
    EXPECT_EQ(h.wireless_runs, 1U);
    EXPECT_LT(stop_elapsed, 1000ms) << "StopProjection stalled in audio worker destructor";
    EXPECT_TRUE(h.wireless_audio.has_retiring());
    EXPECT_EQ(h.service.state().projection, ipc::ProjectionState::stopped);

    // Immediately issue a new StartProjection while the first worker is STILL
    // blocked inside open(), then run a second wireless startup on a thread and
    // verify the display completes AAL1 while the first open is STILL blocked.
    ASSERT_TRUE(h.service.start_projection(h.owner));
    wr::WirelessAudioStartupResult restart{};
    std::thread restart_thread;
    struct RestartGuard {
        std::mutex& mu;
        std::condition_variable& cv;
        bool& release;
        std::atomic<bool>& running;
        std::thread& thread;
        ~RestartGuard() {
            running.store(false);
            {
                std::lock_guard lock(mu);
                release = true;
            }
            cv.notify_all();
            if (thread.joinable()) thread.join();
        }
    } restart_guard{gate_mu, gate_cv, release_first_open, running_flag, restart_thread};

    restart_thread = std::thread([&] {
        restart = wr::start_wireless_audio_ready(
            h.wireless_audio,
            [&] {
                return std::make_unique<aa::audio::AudioRenderWorker>(
                    aa::audio::pcm_router_config(), aa::audio::AudioTelemetryCallbacks{},
                    [&](const aa::audio::RouterConfig& config)
                        -> aa::core::Result<aa::audio::AudioRouter> {
                        {
                            std::lock_guard lock(gate_mu);
                            ++open_calls;
                        }
                        return aa::audio::detail::open_router_with_sink_for_test(
                            config, std::make_unique<NullAudioSink>());
                    });
            },
            [](aa::core::Milliseconds) -> aa::core::Result<void> { return {}; },
            [&] { return h.service.state(); },
            *h.server, &h.broker,
            [&](ipc::StateSnapshot current, const std::optional<aa::trust::TransportIdentity>&) {
                return current.projection == ipc::ProjectionState::projecting;
            },
            std::chrono::steady_clock::now() + 5s, running_flag);
    });

    // Display connects and completes AAL1 while the first open is STILL blocked.
    auto consumer = ipc::connect_video_consumer(
        h.video_path, {{}, ipc::current_uid(), aa::core::Milliseconds{1500}});

    // Now release the first open so the second worker finishes opening and
    // join restart_thread before inspecting shared state.
    {
        std::lock_guard lock(gate_mu);
        release_first_open = true;
    }
    gate_cv.notify_all();
    restart_thread.join();

    ASSERT_TRUE(consumer) << "next StartProjection AAL1 handshake stalled behind retiring audio open";
    EXPECT_FALSE(h.wireless_audio.has_retiring());
    ASSERT_FALSE(restart.stopped);
    ASSERT_TRUE(restart.opened.has_value());
    ASSERT_TRUE(restart.opened->has_value());
    ASSERT_TRUE(restart.worker != nullptr);
    EXPECT_TRUE(h.broker.has_connection());
}

// #520: an open() that never returns, as with a hung sound server. The state
// is shared with the worker's thread, which can outlive the test.
struct HangingOpen final {
    struct State {
        std::mutex mutex;
        std::condition_variable cv;
        bool released{};
        std::atomic<unsigned> opens{};
    };
    std::shared_ptr<State> state{std::make_shared<State>()};
    ~HangingOpen() { release(); }
    void release() {
        std::lock_guard lock(state->mutex);
        state->released = true;
        state->cv.notify_all();
    }
    [[nodiscard]] std::unique_ptr<aa::audio::AudioRenderWorker> worker() const {
        return std::make_unique<aa::audio::AudioRenderWorker>(
            aa::audio::pcm_router_config(), aa::audio::AudioTelemetryCallbacks{},
            [state = state](const aa::audio::RouterConfig& config) -> aa::core::Result<aa::audio::AudioRouter> {
                ++state->opens;
                std::unique_lock lock(state->mutex);
                state->cv.wait(lock, [&] { return state->released; });
                return aa::audio::detail::open_router_with_sink_for_test(config, std::make_unique<NullAudioSink>());
            });
    }
};

TEST(ManagedSupervisor, HungAudioOpenFailsEachStartInBoundedTimeAndRecovers) {
    RealVideoHarness h;
    h.start();
    HangingOpen hang;
    std::atomic<bool> running_flag{true};
    unsigned bus_cycles = 0;
    const auto start = [&] {
        return wr::start_wireless_audio_ready(
            h.wireless_audio, [&] { return hang.worker(); },
            [&](aa::core::Milliseconds) -> aa::core::Result<void> {
                ++bus_cycles;
                return {};
            },
            [&] { return h.service.state(); }, *h.server, &h.broker, {},
            // Ends the wait where nothing else does (before the fix).
            std::chrono::steady_clock::now() + 5s, running_flag, 200ms);
    };
    // The first start times out in open(), the second behind the parked worker.
    for (int attempt = 0; attempt < 2; ++attempt) {
        SCOPED_TRACE(attempt);
        bus_cycles = 0;
        const auto began = std::chrono::steady_clock::now();
        const auto startup = start();
        EXPECT_LT(std::chrono::steady_clock::now() - began, 2s);
        EXPECT_FALSE(startup.stopped);
        ASSERT_TRUE(startup.opened);
        ASSERT_FALSE(startup.opened->has_value());
        EXPECT_EQ(startup.opened->error().code(), ErrorCode::timeout);
        EXPECT_FALSE(startup.worker);
        EXPECT_GT(bus_cycles, 5U);
        EXPECT_EQ(h.wireless_audio.retiring_count(), 1U);
        EXPECT_EQ(hang.state->opens.load(), 1U);  // never two opens at once
    }
    {
        // The old open ends halfway and the new one hangs: one limit for both.
        HangingOpen next;
        std::jthread later{[&] { std::this_thread::sleep_for(600ms); hang.release(); }};
        const auto began = std::chrono::steady_clock::now();
        const auto startup = wr::start_wireless_audio_ready(
            h.wireless_audio, [&] { return next.worker(); },
            [](aa::core::Milliseconds) -> aa::core::Result<void> { return {}; },
            [&] { return h.service.state(); }, *h.server, &h.broker, {},
            std::chrono::steady_clock::now() + 5s, running_flag, 1000ms);
        EXPECT_LT(std::chrono::steady_clock::now() - began, 1400ms);
        ASSERT_TRUE(startup.opened);
        EXPECT_FALSE(startup.opened->has_value());
        EXPECT_EQ(next.state->opens.load(), 1U);
    }
    ASSERT_TRUE(h.wireless_audio.wait_one_for(3s));
    const auto startup = start();
    ASSERT_TRUE(startup.opened);
    EXPECT_TRUE(startup.opened->has_value());
    EXPECT_TRUE(startup.worker);
}

[[noreturn]] void shut_down_with_a_hung_open() {
    ::alarm(10);  // before the fix this never returned
    const HangingOpen hang;
    {
        wr::WirelessAudioLifecycle lifecycle;
        auto worker = hang.worker();
        const wr::RetireAudioAtEnd retire{lifecycle, worker};
    }
    std::exit(wr::finish_process(0) + 1);  // not reached
}

// The whole shutdown, in a process of its own: the parked worker never comes
// back, and the process still ends with the status it was given.
TEST(ManagedSupervisorDeathTest, HungAudioOpenDoesNotBlockProcessExit) {
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    const auto began = std::chrono::steady_clock::now();
    EXPECT_EXIT(shut_down_with_a_hung_open(), ::testing::ExitedWithCode(0), "never finished opening");
    EXPECT_LT(std::chrono::steady_clock::now() - began, 8s);
}

TEST(ManagedSupervisor, StartProjectionFailsWhenListenerDrainCannotClearStaleBacklog) {
    RealVideoHarness h;
    h.approved.push_back({{7}, kWiredIdentity, aa::trust::IdentityStrength::serial_backed});
    h.attached = {{{7}, "1-2"}};
    ASSERT_TRUE(h.service.register_consumer(h.owner, h.name));
    ASSERT_TRUE(h.service.set_projection_mode(h.owner, "projection_ready"));
    ASSERT_TRUE(h.service.set_transport_enabled(h.owner, "wireless", false));

    // Queue a stale client in the listener backlog before StartProjection.
    const int stale_fd = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    ASSERT_GE(stale_fd, 0);
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    ASSERT_LT(h.video_path.value.size(), sizeof(addr.sun_path));
    std::memcpy(addr.sun_path, h.video_path.value.c_str(), h.video_path.value.size() + 1);
    ASSERT_EQ(::connect(stale_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)), 0);

    // Exhaust descriptors so the pre-StartProjection drain hits EMFILE.
    // StartProjection MUST fail rather than acknowledging with a stale peer queued.
    aa::core::Result<void> start_result{};
    {
        SupervisorFdBudgetGuard fd_guard;
        ASSERT_TRUE(fd_guard.engage(/*free_slots=*/0));
        start_result = h.service.start_projection(h.owner);
    }
    ASSERT_FALSE(start_result);
    EXPECT_EQ(start_result.error().code(), ErrorCode::transport_io);
    EXPECT_EQ(h.service.state().projection, ipc::ProjectionState::stopped);

    const bool saw_start_failed = std::any_of(
        h.events.events.begin(), h.events.events.end(), [](const ipc::ControlEvent& ev) {
            const auto* diag = std::get_if<ipc::DiagnosticEmitted>(&ev);
            return diag != nullptr && diag->severity == ipc::DiagnosticSeverity::error &&
                   diag->event == "projection_start_failed";
        });
    EXPECT_TRUE(saw_start_failed);

    // Once descriptors recover, retrying StartProjection drains the stale peer
    // cleanly before acknowledging and admits only the new display client.
    ASSERT_TRUE(h.service.start_projection(h.owner));
    pollfd pfd{stale_fd, POLLIN, 0};
    ASSERT_EQ(::poll(&pfd, 1, 500), 1);
    std::array<std::uint8_t, ipc::kLimitsRecordBytes> rx{};
    EXPECT_EQ(::recv(stale_fd, rx.data(), rx.size(), MSG_DONTWAIT), 0);
    ::close(stale_fd);

    h.step();
    EXPECT_FALSE(h.broker.has_connection());
    auto fresh_consumer =
        connect_via_supervisor(h.video_path, *h.server, h.broker, [&] { h.step(); });
    ASSERT_TRUE(fresh_consumer);
}

TEST(ManagedSupervisor, ExpiredVideoHandshakeReportsSetupFailureWhileIdlePollStaysQuiet) {
    RealVideoHarness h;
    h.start();
    ASSERT_TRUE(h.server);
    auto now = std::chrono::steady_clock::now();
    h.server->set_clock_for_test([&] { return now; });
    EXPECT_FALSE(h.broker.poll(*h.server));
    EXPECT_TRUE(h.broker_errors.empty());

    const int client = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    ASSERT_GE(client, 0);
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    ASSERT_LT(h.video_path.value.size(), sizeof(addr.sun_path));
    std::memcpy(addr.sun_path, h.video_path.value.c_str(), h.video_path.value.size() + 1);
    const int connected = ::connect(client, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    EXPECT_EQ(connected, 0);

    EXPECT_FALSE(h.broker.poll(*h.server));
    EXPECT_TRUE(h.server->has_pending_handshake());
    EXPECT_TRUE(h.broker_errors.empty());
    now += 3s;
    EXPECT_FALSE(h.broker.poll(*h.server));
    EXPECT_FALSE(h.server->has_pending_handshake());
    ::close(client);

    EXPECT_FALSE(h.broker.poll(*h.server));
    EXPECT_EQ(h.broker_errors, (std::vector<std::pair<std::string, ErrorCode>>{
                                   {"video consumer accept", ErrorCode::timeout}}));
    EXPECT_TRUE(std::any_of(
        h.events.events.begin(), h.events.events.end(), [](const ipc::ControlEvent& ev) {
            const auto* diag = std::get_if<ipc::DiagnosticEmitted>(&ev);
            return diag != nullptr && diag->event == "video_consumer_setup_failed";
        }));
}

TEST(ManagedSupervisor, CounterStatePreparationFailureReportsDiagnosticWithoutCompletingAal1) {
    RealVideoHarness h;
    h.approved.push_back({{7}, kWiredIdentity, aa::trust::IdentityStrength::serial_backed});
    h.attached = {{{7}, "1-2"}};
    h.start();
    ASSERT_TRUE(h.service.set_transport_enabled(h.owner, "wireless", false));
    h.step();

    // Queue a raw client with its AAL1 record ready, then engage a 1-fd budget
    // so accept4 succeeds while memfd_create fails with EMFILE.
    const int client_fd = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    ASSERT_GE(client_fd, 0);
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    ASSERT_LT(h.video_path.value.size(), sizeof(addr.sun_path));
    std::memcpy(addr.sun_path, h.video_path.value.c_str(), h.video_path.value.size() + 1);
    ASSERT_EQ(::connect(client_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)), 0);

    std::array<std::uint8_t, ipc::kLimitsRecordBytes> client_record{};
    ipc::encode_limits_record(client_record, ipc::NegotiatedLimits{});
    ASSERT_EQ(::send(client_fd, client_record.data(), client_record.size(), MSG_NOSIGNAL),
              static_cast<ssize_t>(ipc::kLimitsRecordBytes));

    bool changed = false;
    {
        SupervisorFdBudgetGuard fd_guard;
        ASSERT_TRUE(fd_guard.engage(/*free_slots=*/1));
        changed = h.broker.poll(*h.server);
    }
    EXPECT_FALSE(changed);
    EXPECT_FALSE(h.broker.has_connection());
    ASSERT_FALSE(h.broker_errors.empty());
    EXPECT_EQ(h.broker_errors.back().second, ErrorCode::transport_io);

    const bool saw_setup_diag = std::any_of(
        h.events.events.begin(), h.events.events.end(), [](const ipc::ControlEvent& ev) {
            const auto* diag = std::get_if<ipc::DiagnosticEmitted>(&ev);
            return diag != nullptr && diag->severity == ipc::DiagnosticSeverity::error &&
                   diag->event == "video_consumer_setup_failed";
        });
    EXPECT_TRUE(saw_setup_diag);

    // The client must NOT have received a server AAL1 record before EOF/reset.
    pollfd pfd{client_fd, POLLIN, 0};
    ASSERT_EQ(::poll(&pfd, 1, 500), 1);
    std::array<std::uint8_t, ipc::kLimitsRecordBytes> rx{};
    errno = 0;
    const ssize_t got = ::recv(client_fd, rx.data(), rx.size(), MSG_DONTWAIT);
    EXPECT_TRUE(got == 0 || (got == -1 && errno == ECONNRESET))
        << "got=" << got << " errno=" << errno;
    ::close(client_fd);

    // Once descriptors recover, a legitimate consumer connects cleanly.
    auto active_consumer =
        connect_via_supervisor(h.video_path, *h.server, h.broker, [&] { h.step(); });
    ASSERT_TRUE(active_consumer);
    const auto active_gen = h.broker.generation();

    // A replacement whose counter-state preparation fails must close before
    // AAL1, emit another diagnostic, and leave the existing producer intact.
    const int repl_fd = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    ASSERT_GE(repl_fd, 0);
    ASSERT_EQ(::connect(repl_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)), 0);
    ASSERT_EQ(::send(repl_fd, client_record.data(), client_record.size(), MSG_NOSIGNAL),
              static_cast<ssize_t>(ipc::kLimitsRecordBytes));

    const auto errors_before = h.broker_errors.size();
    {
        SupervisorFdBudgetGuard fd_guard;
        ASSERT_TRUE(fd_guard.engage(/*free_slots=*/1));
        changed = h.broker.poll(*h.server);
    }
    EXPECT_FALSE(changed);
    EXPECT_EQ(h.broker.generation(), active_gen);
    EXPECT_TRUE(h.broker.has_connection());
    EXPECT_GT(h.broker_errors.size(), errors_before);

    pollfd repl_pfd{repl_fd, POLLIN, 0};
    ASSERT_EQ(::poll(&repl_pfd, 1, 500), 1);
    errno = 0;
    const ssize_t repl_got = ::recv(repl_fd, rx.data(), rx.size(), MSG_DONTWAIT);
    EXPECT_TRUE(repl_got == 0 || (repl_got == -1 && errno == ECONNRESET))
        << "repl_got=" << repl_got << " errno=" << errno;
    ::close(repl_fd);

    aa::protocol::MessageHeader hdr{};
    hdr.timestamp = aa::core::Nanoseconds{2'000'000};
    ASSERT_TRUE(h.wired_outlet->on_message({hdr, idr_au(0xD4)}));
    ASSERT_TRUE(recv_complete(active_consumer.value()));
    EXPECT_EQ(active_consumer.value().access_unit().payload.back(), 0xD4U);
    EXPECT_EQ(active_consumer.value().rejected(), 0U);
}

TEST(ManagedSupervisor, ConnectHelperFailsBoundedWhenServerNeverAccepts) {
    RealVideoHarness h;
    ASSERT_TRUE(h.policy.check_ready());
    // Step callback intentionally does not poll the server; connect_via_supervisor
    // must return timeout cleanly rather than spinning forever.
    const auto started = std::chrono::steady_clock::now();
    auto res = connect_via_supervisor(
        h.video_path, *h.server, h.broker, [] {}, aa::core::Milliseconds{100}, 1000ms);
    const auto elapsed = std::chrono::steady_clock::now() - started;
    ASSERT_FALSE(res);
    EXPECT_EQ(res.error().code(), ErrorCode::timeout);
    EXPECT_LT(elapsed, 2000ms);
}

} // namespace
