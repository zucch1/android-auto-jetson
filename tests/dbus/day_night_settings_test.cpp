// SPDX-License-Identifier: GPL-3.0-or-later
// SetDayNight / GetDayNight (contract 1.9.0, #221, #343): the consumer's
// day/night choice, its persistence, the live hand-over generation and the
// active-consumer gate.
#include <aa/ipc/ControlService.hpp>
#include <aa/ipc/DayNightSettings.hpp>
#include <aa/ipc/StateFile.hpp>

#include "fakes.hpp"
#include "../trust/syscall_faults.hpp"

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
using aa::ipc::DayNightSettings;
namespace faults = aa::trust::test::faults;

constexpr std::uint32_t kSessionUid = 1000;

struct TempDir final {
    std::filesystem::path path;
    TempDir() {
        auto pattern = (std::filesystem::temp_directory_path() / "aa-day-night-XXXXXX").string();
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

TEST(DayNightSettings, DefaultsToDayAndReportsLive) {
    const DayNightSettings settings;
    EXPECT_FALSE(settings.night());
    EXPECT_EQ(settings.generation(), 0U);
    EXPECT_EQ(settings.status(), (std::map<std::string, std::string>{
                                     {"mode", "day"}, {"takes_effect", "live"}, {"source", "default"}}));
}

TEST(DayNightSettings, OperatorDefaultIsReportedUntilAConsumerChooses) {
    // Review P2-2: the standalone wired receiver's --night-mode night is what
    // GetDayNight reports (source default) and what the phone gets.
    DayNightSettings settings;
    const auto seen_before = settings.generation();
    settings.set_default(DayNightSettings::Mode::night);
    EXPECT_TRUE(settings.night());
    EXPECT_EQ(settings.status().at("mode"), "night");
    EXPECT_EQ(settings.status().at("source"), "default");
    EXPECT_EQ(settings.generation(), seen_before);
    ASSERT_TRUE(settings.set("day"));
    EXPECT_EQ(settings.status().at("source"), "consumer");
    settings.set_default(DayNightSettings::Mode::night);
    EXPECT_FALSE(settings.night());
    EXPECT_EQ(settings.status().at("mode"), "day");
}

TEST(DayNightSettings, AcceptsOnlyDayAndNight) {
    DayNightSettings settings;
    for (const auto* bad : {"", "auto", "Night", "night ", "dark", "1"}) {
        const auto refused = settings.set(bad);
        ASSERT_FALSE(refused) << bad;
        EXPECT_EQ(refused.error().code(), ErrorCode::invalid_argument);
    }
    EXPECT_EQ(settings.generation(), 0U);
    ASSERT_TRUE(settings.set("night"));
    EXPECT_TRUE(settings.night());
    EXPECT_EQ(settings.status().at("source"), "consumer");
    ASSERT_TRUE(settings.set("day"));
    EXPECT_FALSE(settings.night());
}

TEST(DayNightSettings, LatestAcceptedSetWinsForEachReader) {
    // Latest-value-wins (PR #358 review): pending calls coalesce per reader.
    DayNightSettings settings;
    std::uint64_t session = settings.generation();
    std::uint64_t worker = settings.generation();
    EXPECT_EQ(settings.take(session), std::nullopt);
    ASSERT_TRUE(settings.set("night"));
    EXPECT_EQ(settings.take(session), std::optional<bool>{true});
    EXPECT_EQ(settings.take(session), std::nullopt);
    // A same-mode call re-arms delivery (the phone has no reply to rely on).
    ASSERT_TRUE(settings.set("night"));
    EXPECT_EQ(settings.take(session), std::optional<bool>{true});
    EXPECT_EQ(settings.take(session), std::nullopt);
    // Calls not yet taken coalesce: only the latest is handed over, once.
    ASSERT_TRUE(settings.set("night"));
    ASSERT_TRUE(settings.set("day"));
    EXPECT_EQ(settings.take(session), std::optional<bool>{false});
    EXPECT_EQ(settings.take(session), std::nullopt);
    // Each reader coalesces on its own: the worker skipped every earlier call.
    EXPECT_EQ(settings.take(worker), std::optional<bool>{false});
    EXPECT_EQ(settings.take(worker), std::nullopt);
}

TEST(DayNightSettings, PersistsAcrossRestarts) {
    TempDir dir;
    ASSERT_FALSE(dir.path.empty());
    const auto file = dir.path / "day-night";
    {
        DayNightSettings settings{file};
        ASSERT_TRUE(settings.load());  // absent: day
        EXPECT_FALSE(settings.night());
        ASSERT_TRUE(settings.set("night"));
    }
    EXPECT_EQ(read(file), "mode=night\n");
    DayNightSettings restarted{file};
    ASSERT_TRUE(restarted.load());
    EXPECT_TRUE(restarted.night());
    EXPECT_EQ(restarted.status().at("source"), "consumer");
    // A reader that starts before load() still gets the saved value.
    std::uint64_t seen = 0;
    EXPECT_EQ(restarted.take(seen), std::optional<bool>{true});
}

TEST(DayNightSettings, MalformedFileIsRefusedAndLeavesDay) {
    TempDir dir;
    ASSERT_FALSE(dir.path.empty());
    const auto file = dir.path / "day-night";
    for (const auto* text : {"mode=night", "night\n", "mode=auto\n", "mode=night\nmode=day\n", "mode=\n"}) {
        write(file, text);
        DayNightSettings settings{file};
        const auto loaded = settings.load();
        ASSERT_FALSE(loaded) << text;
        EXPECT_EQ(loaded.error().code(), ErrorCode::config_invalid);
        EXPECT_FALSE(settings.night());
        EXPECT_EQ(settings.status().at("source"), "default");
    }
}

TEST(DayNightSettings, LoadRefusesSymlinkAndDirectory) {
    TempDir dir;
    ASSERT_FALSE(dir.path.empty());
    const auto target = dir.path / "saved";
    const auto symlink = dir.path / "symlink";
    write(target, "mode=night\n");
    std::filesystem::create_symlink(target, symlink);
    for (const auto& file : {symlink, dir.path}) {
        DayNightSettings settings{file};
        const auto loaded = settings.load();
        ASSERT_FALSE(loaded) << file;
        EXPECT_EQ(loaded.error().code(), ErrorCode::transport_io);
        EXPECT_FALSE(settings.night());
        EXPECT_EQ(settings.generation(), 0U);
    }
}

TEST(DayNightSettings, StateFileRejectsTheReadCapacityBoundary) {
    TempDir dir;
    ASSERT_FALSE(dir.path.empty());
    const auto file = dir.path / "day-night";
    const std::string contents(63, 'x');
    write(file, contents);
    const auto below_limit = aa::ipc::read_state_file(file, 64);
    ASSERT_TRUE(below_limit);
    EXPECT_EQ(below_limit.value(), std::optional<std::string>{contents});

    write(file, contents + 'x');
    const auto at_limit = aa::ipc::read_state_file(file, 64);
    ASSERT_FALSE(at_limit);
    EXPECT_EQ(at_limit.error().code(), ErrorCode::config_invalid);
}

TEST(DayNightSettings, FailedWriteKeepsOldFileAndRemovesTemporaryFile) {
    for (const auto phase : {faults::Fault::temp_fsync, faults::Fault::renameat}) {
        SCOPED_TRACE(phase == faults::Fault::temp_fsync ? "temp fsync" : "renameat");
        TempDir dir;
        ASSERT_FALSE(dir.path.empty());
        const auto file = dir.path / "day-night";
        DayNightSettings settings{file};
        ASSERT_TRUE(settings.set("day"));

        {
            const faults::ScopedFault fault{phase};
            const auto set = settings.set("night");
            ASSERT_FALSE(set);
            EXPECT_EQ(set.error().code(), ErrorCode::transport_io);
        }
        EXPECT_EQ(read(file), "mode=day\n");
        std::vector<std::filesystem::path> files;
        for (const auto& entry : std::filesystem::directory_iterator(dir.path)) {
            files.push_back(entry.path().filename());
        }
        EXPECT_EQ(files, (std::vector<std::filesystem::path>{"day-night"}));
    }
}

TEST(DayNightSettings, WriteRefusesSymlinkedParent) {
    TempDir dir;
    ASSERT_FALSE(dir.path.empty());
    const auto real = dir.path / "real";
    const auto alias = dir.path / "alias";
    ASSERT_TRUE(std::filesystem::create_directory(real));
    std::filesystem::create_directory_symlink(real, alias);
    write(real / "day-night", "mode=day\n");

    DayNightSettings settings{alias / "day-night"};
    const auto set = settings.set("night");
    ASSERT_FALSE(set);
    EXPECT_EQ(set.error().code(), ErrorCode::transport_io);
    EXPECT_EQ(read(real / "day-night"), "mode=day\n");
    EXPECT_FALSE(settings.night());
    EXPECT_EQ(settings.generation(), 0U);
}

TEST(DayNightSettings, DirectorySyncFailureKeepsCommittedValue) {
    TempDir dir;
    ASSERT_FALSE(dir.path.empty());
    const auto file = dir.path / "day-night";
    DayNightSettings settings{file};
    ASSERT_TRUE(settings.set("day"));
    auto seen = settings.generation();
    {
        const faults::ScopedFault fault{faults::Fault::dir_fsync};
        const auto set = settings.set("night");
        ASSERT_FALSE(set);
        EXPECT_EQ(set.error().code(), ErrorCode::trust_store_not_durable);
    }
    EXPECT_TRUE(settings.night());
    EXPECT_EQ(settings.take(seen), std::optional<bool>{true});
    EXPECT_EQ(read(file), "mode=night\n");
}

TEST(DayNightSettings, RetriesInterruptedFileAndDirectorySync) {
    TempDir dir;
    ASSERT_FALSE(dir.path.empty());
    const auto file = dir.path / "day-night";
    DayNightSettings settings{file};
    for (const auto phase : {faults::Fault::temp_fsync_eintr_once, faults::Fault::dir_fsync_eintr_once}) {
        SCOPED_TRACE(static_cast<int>(phase));
        ASSERT_TRUE(settings.set("day"));
        const faults::ScopedFault fault{phase};
        ASSERT_TRUE(settings.set("night"));
        EXPECT_TRUE(settings.night());
        EXPECT_EQ(read(file), "mode=night\n");
    }
}

TEST(DayNightSettings, UnwritableFileChangesNothing) {
    TempDir dir;
    ASSERT_FALSE(dir.path.empty());
    DayNightSettings settings{dir.path / "missing" / "day-night"};
    const auto refused = settings.set("night");
    ASSERT_FALSE(refused);
    EXPECT_NE(refused.error().code(), ErrorCode::invalid_argument);
    EXPECT_FALSE(settings.night());
    EXPECT_EQ(settings.generation(), 0U);
}

struct Fixture final {
    aa::ipc::test::FakePeerCredentials credentials{};
    aa::ipc::test::RecordingEventSink events{};
    aa::ipc::test::SequencePairingIds ids{};
    aa::ipc::test::RecordingPhoneDirectory phones{};
    DayNightSettings day_night{};
    ControlService service;

    explicit Fixture(bool supported = true)
        : service(ControlServiceConfig{kSessionUid},
                  [&] {
                      ControlServiceDeps deps{credentials, events, ids, phones};
                      deps.session_active = [] { return true; };
                      if (supported) deps.day_night = &day_night;
                      return deps;
                  }()) {}
};

TEST(DayNightSettings, OnlyTheActiveConsumerMaySetOrRead) {
    Fixture fixture;
    const BusName consumer{":1.10"};
    const BusName name{"org.custom.ConsumerA"};
    const BusName other{":1.11"};
    const BusName foreign{":1.12"};
    fixture.credentials.add_connection(consumer, kSessionUid);
    fixture.credentials.add_connection(other, kSessionUid);
    fixture.credentials.add_connection(foreign, kSessionUid + 1);
    fixture.credentials.set_owner(name, consumer);

    // Nobody registered yet.
    EXPECT_FALSE(fixture.service.set_day_night(consumer, "night"));
    EXPECT_FALSE(fixture.service.day_night_status(consumer));
    ASSERT_TRUE(fixture.service.register_consumer(consumer, name));
    for (const auto& caller : {other, foreign}) {
        const auto set = fixture.service.set_day_night(caller, "night");
        ASSERT_FALSE(set);
        EXPECT_EQ(set.error().code(), ErrorCode::ipc_peer_unauthorized);
        EXPECT_FALSE(fixture.service.day_night_status(caller));
    }
    EXPECT_FALSE(fixture.day_night.night());

    ASSERT_TRUE(fixture.service.set_day_night(consumer, "night"));
    EXPECT_TRUE(fixture.day_night.night());
    const auto status = fixture.service.day_night_status(consumer);
    ASSERT_TRUE(status);
    EXPECT_EQ(status.value().at("mode"), "night");
    EXPECT_EQ(status.value().at("takes_effect"), "live");
    const auto bad = fixture.service.set_day_night(consumer, "auto");
    ASSERT_FALSE(bad);
    EXPECT_EQ(bad.error().code(), ErrorCode::invalid_argument);
}

TEST(DayNightSettings, CapabilityIsExtendedOnlyAndLegacyMapStaysFrozen) {
    Fixture supported;
    EXPECT_EQ(supported.service.capabilities().at("display.day_night"), "true");
    EXPECT_FALSE(supported.service.legacy_capabilities().contains("display.day_night"));
    EXPECT_LE(supported.service.legacy_capabilities().size(), 16U);

    Fixture unsupported{false};
    EXPECT_FALSE(unsupported.service.capabilities().contains("display.day_night"));
    const BusName consumer{":1.10"};
    const BusName name{"org.custom.ConsumerA"};
    unsupported.credentials.add_connection(consumer, kSessionUid);
    unsupported.credentials.set_owner(name, consumer);
    ASSERT_TRUE(unsupported.service.register_consumer(consumer, name));
    const auto set = unsupported.service.set_day_night(consumer, "night");
    ASSERT_FALSE(set);
    EXPECT_EQ(set.error().code(), ErrorCode::session_illegal_transition);
}

} // namespace
