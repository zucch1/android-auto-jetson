// SPDX-License-Identifier: GPL-3.0-or-later
// SetDayNight / GetDayNight (contract 1.9.0, #221, #343): the consumer's
// day/night choice, its persistence, the live hand-over generation and the
// active-consumer gate.
#include <aa/ipc/ControlService.hpp>
#include <aa/ipc/DayNightSettings.hpp>
#include <aa/ipc/StateFile.hpp>

#include "fakes.hpp"
#include "../../tools/RunRecord.hpp"
#include "../trust/syscall_faults.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <map>
#include <string>
#include <system_error>
#include <thread>
#include <tuple>
#include <utility>
#include <variant>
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
// Wait for the write itself, even when other work stalls this disk.
constexpr std::chrono::milliseconds kAnyDisk{60000};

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
        settings.writer()->set_patience(kAnyDisk);
        ASSERT_TRUE(settings.set("day"));
        ASSERT_TRUE(settings.writer()->flush());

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
    settings.writer()->set_patience(kAnyDisk);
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
    settings.writer()->set_patience(kAnyDisk);
    ASSERT_TRUE(settings.set("day"));
    ASSERT_TRUE(settings.writer()->flush());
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
    settings.writer()->set_patience(kAnyDisk);
    for (const auto phase : {faults::Fault::temp_fsync_eintr_once, faults::Fault::dir_fsync_eintr_once}) {
        SCOPED_TRACE(static_cast<int>(phase));
        ASSERT_TRUE(settings.set("day"));
        ASSERT_TRUE(settings.writer()->flush());
        const faults::ScopedFault fault{phase};
        ASSERT_TRUE(settings.set("night"));
        ASSERT_TRUE(settings.writer()->flush());
        EXPECT_TRUE(settings.night());
        EXPECT_EQ(read(file), "mode=night\n");
    }
}

// #392: the disk stalls, the setter succeeds, and only then does the write fail.
TEST(DayNightSettings, FailureAfterAStallIsVisibleUntilTheNextSave) {
    TempDir dir;
    ASSERT_FALSE(dir.path.empty());
    const auto file = dir.path / "day-night";
    aa::ipc::test::FakePeerCredentials credentials;
    aa::ipc::test::RecordingEventSink events;
    aa::ipc::test::SequencePairingIds ids;
    aa::ipc::test::RecordingPhoneDirectory phones;
    DayNightSettings settings{file};
    ControlServiceDeps deps{credentials, events, ids, phones};
    deps.day_night = &settings;
    ControlService service{ControlServiceConfig{kSessionUid}, std::move(deps)};
    const BusName consumer{":1.10"};
    const BusName name{"org.custom.ConsumerA"};
    credentials.add_connection(consumer, kSessionUid);
    credentials.set_owner(name, consumer);
    ASSERT_TRUE(service.register_consumer(consumer, name));
    const auto reported = [&] {
        service.refresh_consumer_owner();
        return std::count_if(events.events.begin(), events.events.end(), [](const auto& event) {
            const auto* diagnostic = std::get_if<aa::ipc::DiagnosticEmitted>(&event);
            return diagnostic && diagnostic->event == "settings_save_failed";
        });
    };
    const auto save_state = [&] { return service.day_night_status(consumer).value().at("save"); };
    EXPECT_EQ(save_state(), "saved");
    ASSERT_TRUE(service.set_day_night(consumer, "day"));
    ASSERT_TRUE(settings.writer()->flush());

    int expected = 0;
    for (const auto& [phase, state, code, content] :
         {std::tuple{faults::Fault::temp_fsync, "failed", ErrorCode::transport_io, "mode=day\n"},
          std::tuple{faults::Fault::dir_fsync, "not_durable", ErrorCode::trust_store_not_durable,
                     "mode=night\n"}}) {
        SCOPED_TRACE(state);
        const faults::ScopedFault fault{phase};
        {
            faults::ScopedStall stall;
            ASSERT_TRUE(service.set_day_night(consumer, "night"));
            EXPECT_EQ(save_state(), "pending");
            EXPECT_EQ(reported(), expected);
        }
        const auto flushed = settings.writer()->flush();
        ASSERT_FALSE(flushed);
        EXPECT_EQ(flushed.error().code(), code);
        // The accepted value stays in force; the getter and one signal say it is not saved.
        EXPECT_TRUE(settings.night());
        EXPECT_EQ(save_state(), state);
        EXPECT_EQ(read(file), content);
        ++expected;
        EXPECT_EQ(reported(), expected);
        EXPECT_EQ(reported(), expected);
    }
    // A change refused in time changes nothing, so the older problem still shows.
    {
        settings.writer()->set_patience(kAnyDisk);
        const faults::ScopedFault fault{faults::Fault::temp_fsync};
        EXPECT_FALSE(service.set_day_night(consumer, "day"));
    }
    EXPECT_EQ(save_state(), "not_durable");
    ASSERT_TRUE(service.set_day_night(consumer, "night"));
    ASSERT_TRUE(settings.writer()->flush());
    EXPECT_EQ(save_state(), "saved");
    EXPECT_EQ(reported(), expected);
}

TEST(StateFileWriter, NewestValueWinsAndTheDestructorFinishesIt) {
    TempDir dir;
    ASSERT_FALSE(dir.path.empty());
    const auto file = dir.path / "state";
    {
        faults::ScopedStall stall;  // outlives the writer, which is destroyed while stalled
        aa::ipc::StateFileWriter writer{file, std::chrono::milliseconds{20}};
        for (const auto* text : {"one", "two", "three"}) EXPECT_TRUE(writer.save(text));
        EXPECT_EQ(writer.state(), aa::ipc::SaveState::pending);
        EXPECT_FALSE(std::filesystem::exists(file));
        stall.release_after(std::chrono::milliseconds{100});
    }
    EXPECT_EQ(read(file), "three");
}

TEST(StateFileWriter, ANewerPendingSaveClearsAnUnreportedFailure) {
    TempDir dir;
    ASSERT_FALSE(dir.path.empty());
    const auto folder = dir.path / "state.d";
    ASSERT_TRUE(std::filesystem::create_directory(folder));
    aa::ipc::StateFileWriter writer{folder / "state", std::chrono::milliseconds{20}};
    {
        faults::ScopedStall stall;
        ASSERT_TRUE(writer.save("one"));
        std::filesystem::remove_all(folder);  // the held write fails at its rename
    }
    EXPECT_FALSE(writer.flush());
    EXPECT_EQ(writer.state(), aa::ipc::SaveState::failed);
    ASSERT_TRUE(std::filesystem::create_directory(folder));
    faults::ScopedStall stall;
    ASSERT_TRUE(writer.save("two"));
    EXPECT_EQ(writer.state(), aa::ipc::SaveState::pending);
    EXPECT_FALSE(writer.take_failure());
}

using aa::tools::RecordedRun;
using aa::tools::RunRecord;

std::string field(const std::string& text, const std::string& name) {
    const auto at = text.find("\n" + name + " ");
    if (at == std::string::npos) return {};
    const auto from = at + name.size() + 2;
    return text.substr(from, text.find('\n', from) - from);
}

struct RecordFiles final {
    TempDir dir;
    std::filesystem::path store{dir.path / "approved-phones.json"};
    std::filesystem::path marker{dir.path / "started"};
    [[nodiscard]] std::string record(const char* kind = "wired") const {
        return read(dir.path / (std::string{"last-run-"} + kind));
    }
};

TEST(RunRecord, OpenBeforeTheRunAndClosedWithItsTotalsAfter) {
    for (const auto* kind : {"wired", "wireless"}) {
        SCOPED_TRACE(kind);
        RecordFiles files;
        {
            RunRecord record{files.store, kind, kAnyDisk, files.marker};
            RecordedRun run{record};
            const auto until = std::chrono::steady_clock::now() + kAnyDisk;
            while (files.record(kind).empty()) { // open() itself waits only a moment
                ASSERT_LT(std::chrono::steady_clock::now(), until);
                std::this_thread::sleep_for(std::chrono::milliseconds{5});
            }
            EXPECT_EQ(field(files.record(kind), "state"), "open");
            EXPECT_EQ(field(files.record(kind), "run") + "\n", read(files.marker));
            aa::audio::AudioAccount sound;
            sound.stats.frames_decoded = 100;
            sound.stats.frames_retained = 90;
            sound.stats.frames_discarded = 10;
            run.totals.add_sound(sound);
            run.totals.add_sound(sound); // the next projection of the same process
            run.totals.pictures_dropped = 7;
            run.totals.input_dropped = 3;
        }
        const auto text = files.record(kind);
        EXPECT_EQ(field(text, "state"), "closed");
        EXPECT_EQ(field(text, "run") + "\n", read(files.marker));
        EXPECT_EQ(field(text, "sound_tail"), "played");
        EXPECT_EQ(field(text, "sound_decoded"), "200");
        EXPECT_EQ(field(text, "sound_handed_over"), "180");
        EXPECT_EQ(field(text, "sound_discarded"), "20");
        EXPECT_EQ(field(text, "pictures_dropped"), "7");
        EXPECT_EQ(field(text, "input_dropped"), "3");
        EXPECT_EQ(field(text, "lost_runs"), "0");
    }
}

TEST(RunRecord, ARunWithoutItsTotalsStaysOpenAndTheNextOnesCountIt) {
    RecordFiles files;
    const auto unfinished = [&] { // as a killed process leaves it
        RunRecord record{files.store, "wired", kAnyDisk, files.marker};
        RecordedRun run{record};
        run.totals.add_sound(std::nullopt);
    };
    const auto whole = [&] {
        RunRecord record{files.store, "wired", kAnyDisk, files.marker};
        const RecordedRun run{record};
    };
    whole();
    EXPECT_EQ(field(files.record(), "lost_runs"), "0");
    unfinished();
    EXPECT_EQ(field(files.record(), "state"), "open");
    unfinished();
    whole();
    whole();
    EXPECT_EQ(field(files.record(), "state"), "closed");
    EXPECT_EQ(field(files.record(), "lost_runs"), "2");
    // Of another boot: nothing of it can still be queued.
    auto text = files.record();
    text.replace(text.find("boot ") + 5, 36, std::string(36, 'a'));
    write(files.dir.path / "last-run-wired", text);
    std::filesystem::remove(files.marker);
    whole();
    EXPECT_EQ(field(files.record(), "lost_runs"), "0");
}

TEST(RunRecord, AStalledDiskHoldsNeitherTheStartNorTheEnd) {
    RecordFiles files;
    { RunRecord record{files.store, "wired", kAnyDisk, files.marker}; const RecordedRun run{record}; }
    const auto before = files.record();
    faults::ScopedStall stall;
    const auto from = std::chrono::steady_clock::now();
    {
        RunRecord record{files.store, "wired", std::chrono::milliseconds{50}, files.marker};
        const RecordedRun run{record};
    }
    EXPECT_LT(std::chrono::steady_clock::now() - from, std::chrono::seconds{2});
    // The old record is still there, and the marker tells it from this run's.
    EXPECT_EQ(files.record(), before);
    EXPECT_NE(field(before, "run") + "\n", read(files.marker));
    // The writer that was left behind ends with the disk; wait for its file.
    stall.release();
    const auto until = std::chrono::steady_clock::now() + kAnyDisk;
    while (field(files.record(), "run") + "\n" != read(files.marker) ||
           field(files.record(), "state") != "closed") {
        ASSERT_LT(std::chrono::steady_clock::now(), until);
        std::this_thread::sleep_for(std::chrono::milliseconds{5});
    }
}

TEST(RunRecord, AStalledReadIsLeftBehind) {
    std::promise<void> disk;
    const auto from = std::chrono::steady_clock::now();
    EXPECT_FALSE(aa::tools::read_within<int>(std::chrono::milliseconds{50}, [held = disk.get_future().share()] {
        held.wait();
        return 1;
    }));
    EXPECT_LT(std::chrono::steady_clock::now() - from, std::chrono::seconds{2});
    disk.set_value();
    EXPECT_EQ(aa::tools::read_within<int>(kAnyDisk, [] { return 2; }), 2);
}

TEST(RunRecord, AFullDiskLeavesAnOldRecordThatTheMarkerDisowns) {
    RecordFiles files;
    const auto whole = [&] {
        RunRecord record{files.store, "wired", kAnyDisk, files.marker};
        const RecordedRun run{record};
    };
    whole();
    const auto before = files.record();
    {
        const faults::ScopedFault full{faults::Fault::temp_fsync};
        whole();
    }
    EXPECT_EQ(files.record(), before);
    EXPECT_NE(field(before, "run") + "\n", read(files.marker));
    whole();
    EXPECT_EQ(field(files.record(), "run") + "\n", read(files.marker));
    EXPECT_EQ(field(files.record(), "lost_runs"), "1");
}

TEST(DayNightSettings, UnwritableFileChangesNothing) {
    TempDir dir;
    ASSERT_FALSE(dir.path.empty());
    DayNightSettings settings{dir.path / "missing" / "day-night"};
    settings.writer()->set_patience(kAnyDisk);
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
