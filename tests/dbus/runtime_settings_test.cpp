// SPDX-License-Identifier: GPL-3.0-or-later
// GetRuntimeSettings / SetRuntimeSetting / ResetRuntimeSetting (contract
// 1.11.0, #221): typed and bounded operator settings, their persistence, the
// wired worker arguments, the apply-now restart hint and the active-consumer
// gate.
#include <aa/ipc/ControlService.hpp>
#include <aa/ipc/RuntimeSettings.hpp>

#include "fakes.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <system_error>
#include <vector>

#include <gtest/gtest.h>

namespace {

using aa::ErrorCode;
using aa::ipc::BusName;
using aa::ipc::ControlService;
using aa::ipc::ControlServiceConfig;
using aa::ipc::ControlServiceDeps;
using aa::ipc::IdrRecoveryStrategy;
using aa::ipc::RuntimeSettings;
using Transport = aa::ipc::RuntimeSettings::Transport;
using Row = std::map<std::string, std::string>;

constexpr std::uint32_t kSessionUid = 1000;

struct TempDir final {
    std::filesystem::path path;
    TempDir() {
        auto pattern = (std::filesystem::temp_directory_path() / "aa-runtime-settings-XXXXXX").string();
        if (::mkdtemp(pattern.data()) != nullptr) path = pattern;
    }
    ~TempDir() {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
};

void write(const std::filesystem::path& file, const std::string& text) {
    std::ofstream out{file, std::ios::binary | std::ios::trunc};
    out << text;
}

std::string read(const std::filesystem::path& file) {
    std::ifstream in{file, std::ios::binary};
    return {std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
}

Row row(const RuntimeSettings& settings, const std::string& name) {
    for (const auto& entry : settings.rows()) {
        if (entry.at("name") == name) return entry;
    }
    ADD_FAILURE() << "no row " << name;
    return {};
}

TEST(RuntimeSettings, ListsEveryTypedSettingWithItsDefaultAndTiming) {
    const RuntimeSettings settings{{}};
    const auto rows = settings.rows();
    std::vector<std::string> names;
    for (const auto& entry : rows) names.push_back(entry.at("name"));
    EXPECT_EQ(names, (std::vector<std::string>{"wireless.diagnostics", "wireless.idr_recovery",
                                               "wireless.video_pacing", "wireless.video_delay_ms",
                                               "wireless.video_max_unacked", "wired.idr_recovery",
                                               "wired.video_pacing", "wired.video_delay_ms", "driving_limits"}));
    EXPECT_EQ(row(settings, "wireless.diagnostics"),
              (Row{{"name", "wireless.diagnostics"}, {"transport", "wireless"}, {"type", "choice"},
                   {"choices", "on,off"}, {"value", "off"}, {"default", "off"}, {"source", "default"},
                   {"takes_effect", "live"}, {"apply_class", "live"}}));
    EXPECT_EQ(row(settings, "wireless.video_max_unacked"),
              (Row{{"name", "wireless.video_max_unacked"}, {"transport", "wireless"}, {"type", "integer"},
                   {"min", "1"}, {"max", "8"}, {"value", "4"}, {"default", "4"}, {"source", "default"},
                   {"takes_effect", "next_projection"}, {"apply_class", "reconnect"}}));
    EXPECT_EQ(row(settings, "driving_limits"),
              (Row{{"name", "driving_limits"}, {"transport", "both"}, {"type", "choice"},
                   {"choices", "on,off"}, {"value", "off"}, {"default", "off"}, {"source", "default"},
                   {"takes_effect", "next_projection"}, {"apply_class", "reconnect"}}));
    const auto delay = row(settings, "wired.video_delay_ms");
    EXPECT_EQ(delay.at("type"), "match_or_integer");
    EXPECT_EQ(delay.at("choices"), "match");
    EXPECT_EQ(delay.at("min"), "0");
    EXPECT_EQ(delay.at("max"), "180");
    EXPECT_EQ(delay.at("value"), "match");
    EXPECT_EQ(delay.at("takes_effect"), "next_session");
    EXPECT_EQ(row(settings, "wired.idr_recovery").at("takes_effect"), "live");
    EXPECT_EQ(row(settings, "wired.idr_recovery").at("choices"), "auto,nudge,transition");
    EXPECT_EQ(row(settings, "wireless.video_pacing").at("value"), "on");
    EXPECT_EQ(row(settings, "wired.video_pacing").at("value"), "off");
    for (const auto& entry : rows) {
        // No audio, socket, path, address or identifier ever appears.
        EXPECT_EQ(entry.at("name").find("audio"), std::string::npos);
        EXPECT_FALSE(entry.contains("pending")) << "no session running";
    }
}

TEST(RuntimeSettings, OperatorFlagsAreTheDefaults) {
    RuntimeSettings::Defaults defaults;
    defaults.wireless_diagnostics = true;
    defaults.wireless_idr_recovery = IdrRecoveryStrategy::nudge;
    defaults.wireless_video_pacing = false;
    defaults.wireless_video_delay_ms = 90;
    defaults.wireless_video_max_unacked = 2;
    const RuntimeSettings settings{defaults};
    EXPECT_TRUE(settings.diagnostics());
    EXPECT_EQ(settings.idr_recovery(Transport::wireless), IdrRecoveryStrategy::nudge);
    EXPECT_EQ(settings.idr_recovery(Transport::wired), IdrRecoveryStrategy::auto_escalate);
    EXPECT_FALSE(settings.video_pacing(Transport::wireless));
    EXPECT_EQ(settings.video_delay_ms(Transport::wireless), std::optional<std::int64_t>{90});
    EXPECT_EQ(settings.video_max_unacked(), 2U);
    EXPECT_EQ(row(settings, "wireless.video_delay_ms").at("default"), "90");
    EXPECT_TRUE(settings.wired_worker_arguments().empty());
}

TEST(RuntimeSettings, ValidatesTypeAndBoundsAndChangesNothingOnRefusal) {
    RuntimeSettings settings{{}};
    const std::vector<std::pair<std::string, std::string>> refused{
        {"", "on"}, {"wireless.audio_playout_ms", "60"}, {"audio_sink", "pulse"}, {"store_dir", "/tmp"},
        {"wireless.diagnostics", "true"}, {"wireless.diagnostics", "ON"}, {"wireless.diagnostics", ""},
        {"wireless.idr_recovery", "auto_escalate"}, {"wired.idr_recovery", "focus"},
        {"wireless.video_max_unacked", "0"}, {"wireless.video_max_unacked", "9"},
        {"wireless.video_max_unacked", "-1"}, {"wireless.video_max_unacked", "4 "},
        {"wireless.video_max_unacked", "+4"}, {"wireless.video_max_unacked", "04x"},
        {"wired.video_delay_ms", "181"}, {"wired.video_delay_ms", "-5"}, {"wired.video_delay_ms", "Match"},
        {"wired.video_delay_ms", "99999999999999999999"}, {"wired.video_pacing", "1"},
        // Review of #364: only canonical unsigned decimal (no sign, no padding).
        {"wired.video_delay_ms", "-0"}, {"wired.video_delay_ms", "00"}, {"wired.video_delay_ms", "04"},
        {"wired.video_delay_ms", "+4"}, {"wireless.video_delay_ms", "-0"}, {"wireless.video_max_unacked", "04"},
        {"wireless.video_max_unacked", "-1"}, {"wireless.video_max_unacked", "00"}};
    for (const auto& [name, value] : refused) {
        const auto result = settings.set(name, value);
        ASSERT_FALSE(result) << name << "=" << value;
        EXPECT_EQ(result.error().code(), ErrorCode::invalid_argument) << name << "=" << value;
    }
    EXPECT_EQ(settings.generation(), 0U);
    const auto reset = settings.reset("wireless.audio_playout_ms");
    ASSERT_FALSE(reset);
    EXPECT_EQ(reset.error().code(), ErrorCode::invalid_argument);

    ASSERT_TRUE(settings.set("wireless.video_max_unacked", "8"));
    ASSERT_TRUE(settings.set("wired.video_delay_ms", "0"));
    ASSERT_TRUE(settings.set("wired.video_delay_ms", "180"));
    ASSERT_TRUE(settings.set("wireless.video_delay_ms", "match"));
    EXPECT_EQ(settings.video_max_unacked(), 8U);
    EXPECT_EQ(settings.video_delay_ms(Transport::wired), std::optional<std::int64_t>{180});
    EXPECT_EQ(row(settings, "wired.video_delay_ms").at("source"), "consumer");
}

TEST(RuntimeSettings, FixedVideoHoldNeedsAPlayoutBuffer) {
    // validate_playout_options: a fixed hold > 0 without a playout buffer
    // only skews A/V, so the consumer cannot set one.
    RuntimeSettings::Defaults defaults;
    defaults.wireless_audio_playout_ms = 0;
    RuntimeSettings settings{defaults};
    const auto refused = settings.set("wireless.video_delay_ms", "40");
    ASSERT_FALSE(refused);
    EXPECT_EQ(refused.error().code(), ErrorCode::invalid_argument);
    ASSERT_TRUE(settings.set("wireless.video_delay_ms", "0"));
    ASSERT_TRUE(settings.set("wired.video_delay_ms", "40"));  // wired playout stays 60 ms
}

TEST(RuntimeSettings, ResetReturnsToTheOperatorDefault) {
    RuntimeSettings settings{{}};
    ASSERT_TRUE(settings.set("wireless.diagnostics", "on"));
    EXPECT_TRUE(settings.diagnostics());
    EXPECT_EQ(row(settings, "wireless.diagnostics").at("source"), "consumer");
    ASSERT_TRUE(settings.reset("wireless.diagnostics"));
    EXPECT_FALSE(settings.diagnostics());
    EXPECT_EQ(row(settings, "wireless.diagnostics").at("source"), "default");
    // Resetting a setting at its default is accepted.
    ASSERT_TRUE(settings.reset("wireless.diagnostics"));
}

TEST(RuntimeSettings, ObserverAndGenerationFollowEveryAcceptedChange) {
    RuntimeSettings settings{{}};
    int calls = 0;
    settings.set_observer([&] {
        ++calls;
        EXPECT_GE(settings.generation(), 1U);  // never called with the lock held
    });
    ASSERT_FALSE(settings.set("wired.idr_recovery", "bogus"));
    EXPECT_EQ(calls, 0);
    ASSERT_TRUE(settings.set("wired.idr_recovery", "transition"));
    ASSERT_TRUE(settings.reset("wired.idr_recovery"));
    EXPECT_EQ(calls, 2);
    EXPECT_EQ(settings.generation(), 2U);
}

TEST(RuntimeSettings, WiredWorkerGetsOnlyTheConsumersWiredChoices) {
    RuntimeSettings settings{{}};
    ASSERT_TRUE(settings.set("wireless.idr_recovery", "nudge"));
    EXPECT_TRUE(settings.wired_worker_arguments().empty());
    ASSERT_TRUE(settings.set("wired.video_delay_ms", "match"));
    ASSERT_TRUE(settings.set("wired.idr_recovery", "transition"));
    ASSERT_TRUE(settings.set("wired.video_pacing", "on"));
    EXPECT_EQ(settings.wired_worker_arguments(),
              (std::vector<std::string>{"--idr-recovery", "transition", "--video-pacing", "on", "--video-delay-ms",
                                        "match"}));
    EXPECT_EQ(settings.idr_recovery(Transport::wired), IdrRecoveryStrategy::transition);
    EXPECT_TRUE(settings.video_pacing(Transport::wired));
}

// #431: one setting for both transports.
TEST(RuntimeSettings, DrivingLimitsCoverBothTransports) {
    RuntimeSettings settings{{}};
    EXPECT_FALSE(settings.driving_limits());
    for (const auto transport : {Transport::wired, Transport::wireless}) {
        ASSERT_TRUE(settings.reset("driving_limits"));
        settings.begin_session(transport);
        EXPECT_EQ(row(settings, "driving_limits").at("pending"), "false");
        ASSERT_TRUE(settings.set("driving_limits", "on"));
        EXPECT_TRUE(settings.driving_limits());
        EXPECT_TRUE(settings.restart_pending());
        EXPECT_EQ(row(settings, "driving_limits").at("pending"), "true");
        settings.begin_session(transport);
        EXPECT_FALSE(settings.restart_pending());
    }
    EXPECT_EQ(settings.wired_worker_arguments(), (std::vector<std::string>{"--driving-limits", "on"}));
    EXPECT_FALSE(settings.set("driving_limits", "yes"));

    // The operator's flag reaches the wired worker, and the user can still turn it off.
    RuntimeSettings::Defaults defaults;
    defaults.driving_limits = true;
    RuntimeSettings operated{defaults};
    EXPECT_TRUE(operated.driving_limits());
    EXPECT_EQ(operated.wired_worker_arguments(), (std::vector<std::string>{"--driving-limits", "on"}));
    ASSERT_TRUE(operated.set("driving_limits", "off"));
    EXPECT_FALSE(operated.driving_limits());
    EXPECT_TRUE(operated.wired_worker_arguments().empty());
}

TEST(RuntimeSettings, RestartPendingTracksNonLiveSettingsOfTheRunningTransport) {
    RuntimeSettings settings{{}};
    EXPECT_FALSE(settings.restart_pending());
    settings.begin_session(Transport::wireless);
    EXPECT_FALSE(settings.restart_pending());
    EXPECT_EQ(row(settings, "wireless.video_pacing").at("pending"), "false");
    EXPECT_FALSE(row(settings, "wired.video_pacing").contains("pending"));
    EXPECT_FALSE(row(settings, "wireless.idr_recovery").contains("pending"));
    // Live settings and the other transport's settings never need a restart.
    ASSERT_TRUE(settings.set("wireless.idr_recovery", "transition"));
    ASSERT_TRUE(settings.set("wireless.diagnostics", "on"));
    ASSERT_TRUE(settings.set("wired.video_pacing", "on"));
    EXPECT_FALSE(settings.restart_pending());
    ASSERT_TRUE(settings.set("wireless.video_max_unacked", "2"));
    EXPECT_TRUE(settings.restart_pending());
    EXPECT_EQ(row(settings, "wireless.video_max_unacked").at("pending"), "true");
    // Setting it back to what the session read clears the need.
    ASSERT_TRUE(settings.set("wireless.video_max_unacked", "4"));
    EXPECT_FALSE(settings.restart_pending());
    ASSERT_TRUE(settings.set("wireless.video_max_unacked", "2"));
    // A new session reads the new value.
    settings.begin_session(Transport::wireless);
    EXPECT_FALSE(settings.restart_pending());
    settings.begin_session(Transport::wired);
    ASSERT_TRUE(settings.set("wired.video_delay_ms", "30"));
    EXPECT_TRUE(settings.restart_pending());
    settings.end_session();
    EXPECT_FALSE(settings.restart_pending());
}

TEST(RuntimeSettings, PersistsAcrossRestarts) {
    TempDir dir;
    ASSERT_FALSE(dir.path.empty());
    const auto file = dir.path / "runtime-settings";
    {
        RuntimeSettings settings{{}, file};
        ASSERT_TRUE(settings.load());  // absent: defaults
        ASSERT_TRUE(settings.set("wireless.video_pacing", "off"));
        ASSERT_TRUE(settings.set("wired.idr_recovery", "nudge"));
        ASSERT_TRUE(settings.set("wireless.diagnostics", "on"));
        ASSERT_TRUE(settings.reset("wireless.diagnostics"));
    }
    EXPECT_EQ(read(file), "wired.idr_recovery=nudge\nwireless.video_pacing=off\n");
    RuntimeSettings restarted{{}, file};
    int observed = 0;
    restarted.set_observer([&] { ++observed; });
    ASSERT_TRUE(restarted.load());
    EXPECT_EQ(observed, 1);
    EXPECT_FALSE(restarted.video_pacing(Transport::wireless));
    EXPECT_EQ(restarted.idr_recovery(Transport::wired), IdrRecoveryStrategy::nudge);
    EXPECT_FALSE(restarted.diagnostics());
    EXPECT_EQ(row(restarted, "wired.idr_recovery").at("source"), "consumer");
}

TEST(RuntimeSettings, MalformedFileIsRefusedAndLeavesDefaults) {
    TempDir dir;
    ASSERT_FALSE(dir.path.empty());
    const auto file = dir.path / "runtime-settings";
    for (const auto* text :
         {"wired.idr_recovery=nudge", "wired.idr_recovery\n", "wired.idr_recovery=bogus\n",
          "wired.idr_recovery=nudge\nwired.idr_recovery=auto\n", "unknown.setting=1\n", "=on\n",
          "wireless.video_max_unacked=12\n", "wireless.audio_playout_ms=60\n",
          // Review of #364: a non-canonical saved number falls back to the
          // defaults (the receiver reports the refused load as a warning).
          "wired.video_delay_ms=-0\n", "wired.video_delay_ms=04\n", "wireless.video_max_unacked=+4\n"}) {
        write(file, text);
        RuntimeSettings settings{{}, file};
        const auto loaded = settings.load();
        ASSERT_FALSE(loaded) << text;
        EXPECT_EQ(loaded.error().code(), ErrorCode::config_invalid);
        EXPECT_EQ(settings.idr_recovery(Transport::wired), IdrRecoveryStrategy::auto_escalate);
        EXPECT_EQ(settings.generation(), 0U);
    }
}

TEST(RuntimeSettings, SavedValueTheFlagsNoLongerAllowIsReportedNotApplicable) {
    TempDir dir;
    ASSERT_FALSE(dir.path.empty());
    const auto file = dir.path / "runtime-settings";
    write(file, "wireless.video_delay_ms=40\n");
    RuntimeSettings::Defaults defaults;
    defaults.wireless_audio_playout_ms = 0;  // the operator turned playout off since
    RuntimeSettings settings{defaults, file};
    ASSERT_TRUE(settings.load());
    EXPECT_EQ(settings.video_delay_ms(Transport::wireless), std::nullopt);
    const auto entry = row(settings, "wireless.video_delay_ms");
    EXPECT_EQ(entry.at("source"), "not_applicable");
    EXPECT_EQ(entry.at("saved"), "40");
    EXPECT_EQ(entry.at("value"), "match");
}

TEST(RuntimeSettings, UnwritableFileChangesNothing) {
    TempDir dir;
    ASSERT_FALSE(dir.path.empty());
    RuntimeSettings settings{{}, dir.path / "missing" / "runtime-settings"};
    const auto refused = settings.set("wireless.diagnostics", "on");
    ASSERT_FALSE(refused);
    EXPECT_NE(refused.error().code(), ErrorCode::invalid_argument);
    EXPECT_FALSE(settings.diagnostics());
    EXPECT_EQ(settings.generation(), 0U);
}

struct Fixture final {
    aa::ipc::test::FakePeerCredentials credentials{};
    aa::ipc::test::RecordingEventSink events{};
    aa::ipc::test::SequencePairingIds ids{};
    aa::ipc::test::RecordingPhoneDirectory phones{};
    RuntimeSettings runtime{{}};
    aa::ipc::ProjectionPolicy policy{};
    ControlService service;

    explicit Fixture(bool supported = true)
        : service(ControlServiceConfig{kSessionUid},
                  [&] {
                      ControlServiceDeps deps{credentials, events, ids, phones};
                      deps.session_active = [] { return true; };
                      if (supported) {
                          policy.runtime = &runtime;
                          deps.projection_policy = &policy;
                      }
                      return deps;
                  }()) {}
};

TEST(RuntimeSettings, OnlyTheActiveConsumerMaySetResetOrRead) {
    Fixture fixture;
    const BusName consumer{":1.10"};
    const BusName name{"org.custom.ConsumerA"};
    const BusName other{":1.11"};
    const BusName foreign{":1.12"};
    fixture.credentials.add_connection(consumer, kSessionUid);
    fixture.credentials.add_connection(other, kSessionUid);
    fixture.credentials.add_connection(foreign, kSessionUid + 1);
    fixture.credentials.set_owner(name, consumer);

    EXPECT_FALSE(fixture.service.runtime_settings(consumer));
    EXPECT_FALSE(fixture.service.set_runtime_setting(consumer, "wireless.diagnostics", "on"));
    ASSERT_TRUE(fixture.service.register_consumer(consumer, name));
    for (const auto& caller : {other, foreign}) {
        const auto set = fixture.service.set_runtime_setting(caller, "wireless.diagnostics", "on");
        ASSERT_FALSE(set);
        EXPECT_EQ(set.error().code(), ErrorCode::ipc_peer_unauthorized);
        EXPECT_FALSE(fixture.service.reset_runtime_setting(caller, "wireless.diagnostics"));
        EXPECT_FALSE(fixture.service.runtime_settings(caller));
    }
    EXPECT_FALSE(fixture.runtime.diagnostics());

    ASSERT_TRUE(fixture.service.set_runtime_setting(consumer, "wireless.diagnostics", "on"));
    EXPECT_TRUE(fixture.runtime.diagnostics());
    const auto rows = fixture.service.runtime_settings(consumer);
    ASSERT_TRUE(rows);
    EXPECT_EQ(rows.value().size(), 9U);
    EXPECT_EQ(rows.value().front().at("value"), "on");
    const auto bad = fixture.service.set_runtime_setting(consumer, "wireless.video_max_unacked", "64");
    ASSERT_FALSE(bad);
    EXPECT_EQ(bad.error().code(), ErrorCode::invalid_argument);
    ASSERT_TRUE(fixture.service.reset_runtime_setting(consumer, "wireless.diagnostics"));
    EXPECT_FALSE(fixture.runtime.diagnostics());
}

TEST(RuntimeSettings, CapabilityIsExtendedOnlyAndLegacyMapStaysFrozen) {
    Fixture supported;
    EXPECT_EQ(supported.service.capabilities().at("settings.runtime"), "true");
    EXPECT_FALSE(supported.service.legacy_capabilities().contains("settings.runtime"));
    EXPECT_LE(supported.service.legacy_capabilities().size(), 16U);

    Fixture unsupported{false};
    EXPECT_FALSE(unsupported.service.capabilities().contains("settings.runtime"));
    const BusName consumer{":1.10"};
    const BusName name{"org.custom.ConsumerA"};
    unsupported.credentials.add_connection(consumer, kSessionUid);
    unsupported.credentials.set_owner(name, consumer);
    ASSERT_TRUE(unsupported.service.register_consumer(consumer, name));
    const auto set = unsupported.service.set_runtime_setting(consumer, "wireless.diagnostics", "on");
    ASSERT_FALSE(set);
    EXPECT_EQ(set.error().code(), ErrorCode::session_illegal_transition);
    EXPECT_FALSE(unsupported.service.runtime_settings(consumer));
}

} // namespace
