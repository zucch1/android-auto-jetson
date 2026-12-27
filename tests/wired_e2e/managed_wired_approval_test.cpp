// SPDX-License-Identifier: GPL-3.0-or-later
// Managed wired approval (#455): a never-approved USB phone reaches the
// registered consumer as a receiver-opened pairing request, through the real
// ControlService (managed), the real WiredEnrolment over a real PairingPolicy
// and store, the real USB scans over a scripted sysfs tree, and the packaged
// supervisor loop. Only the enrolment probe worker is scripted: it "switches"
// the device to accessory mode and reports the identity admission refused.
#include "../../tools/wired_enrol_candidate.hpp"
#include "../../tools/wireless-receiver/Supervisor.hpp"
#include "../../tools/wireless-receiver/WiredWorker.hpp"

#include <aa/app/WiredEnrolment.hpp>
#include <aa/ipc/ControlService.hpp>
#include <aa/transport/UsbAoa.hpp>
#include <aa/trust/PairingPolicy.hpp>
#include <aa/trust/Store.hpp>

#include "../dbus/fakes.hpp"
#include "../trust/confirm_settled.hpp"
#include "../trust/fakes.hpp"
#include "../trust/syscall_faults.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <map>

namespace {

namespace wr = aa::wireless_receiver;
namespace ipc = aa::ipc;
namespace trust = aa::trust;
namespace ttest = aa::trust::test;
using aa::ErrorCode;
using namespace std::chrono_literals;

constexpr std::uint32_t kUid = 1000;
constexpr std::string_view kSerial = "MANAGEDFIXTURE01";
const trust::WiredIdentity kPhone{"04e8", "6860", std::string{kSerial}, "samsung", "SM-FIXTURE",
                                  std::string{kSerial}, "1-2"};

struct Device final {
    std::string vendor;
    std::string product;
    std::string serial;
    std::string manufacturer;
    std::string model;
    std::string device_class{"00"};
};

// The Bluetooth helper's confirmation, as the packaged supervisor wires it:
// it refuses anything it did not prepare and records every call.
struct RefusingHelper final : aa::helper::Confirmation {
    unsigned calls{};
    aa::core::Result<void> confirmed(aa::core::ConsumerId, aa::core::PairingRequestId) override {
        ++calls;
        return aa::Error{ErrorCode::helper_rejected};
    }
    aa::core::Result<void> cancel(aa::core::ConsumerId, aa::core::PairingRequestId) override {
        ++calls;
        return aa::Error{ErrorCode::helper_rejected};
    }
    void teardown(aa::core::ConsumerId) override {}
    aa::helper::RevocationAttempt forgotten_v1(const aa::helper::RevocationV1&,
                                               const aa::helper::RevocationProgress&) override {
        ++calls;
        return {};
    }
};

wr::ArbitrationPolicy fast_policy(std::chrono::milliseconds probe_settle) {
    wr::ArbitrationPolicy policy;
    policy.scan_interval = 0ms;
    policy.absent_reset = 3s;
    policy.probe_timeout = 20s;
    policy.probe_settle = probe_settle;
    return policy;
}

struct Fixture {
    ttest::TempStoreDir dir{};
    trust::ApprovedPhoneStore store{dir.file()};
    ttest::ManualClock trust_clock{};
    trust::PairingPolicy policy_dir{store, trust_clock};
    aa::app::WiredEnrolment enrolment{store, trust_clock, policy_dir, policy_dir};
    ipc::test::FakePeerCredentials credentials{};
    ipc::test::RecordingEventSink events{};
    ipc::test::SequencePairingIds ids{};
    ipc::ProjectionPolicy projection{};
    wr::Supervisor::Clock::time_point fake_now{100s};
    RefusingHelper helper{};
    ipc::ControlService service;
    const ipc::BusName owner{":1.40"};
    const ipc::BusName name{"org.custom.Consumer"};
    const ipc::BusName foreign{":1.77"};
    std::filesystem::path sysfs{};

    std::map<std::string, Device> devices{};
    std::vector<std::string> probes{};
    bool probe_running{};
    std::string probe_port{};
    std::string worker_port{};
    std::vector<std::string> returns{};  // return-only runs (#539)
    bool stuck_in_accessory{};
    bool probe_finds_nothing{};
    bool probe_hangs{};
    bool probe_lingers{};  // a stopped probe is not reaped yet (#520)
    bool probe_exiting{};
    unsigned unknown_scans{};
    unsigned probe_stops{};
    unsigned worker_starts{};
    bool worker_running{};
    unsigned wireless_runs{};
    bool probe_returning{};  // the identity is out, the phone not yet back (#539)
    std::function<void(const wr::WirelessKeep&)> during_wireless{};
    std::vector<std::string> reports{};
    wr::Supervisor supervisor;

    explicit Fixture(bool managed = true, bool with_helper = false, std::chrono::milliseconds probe_settle = 0ms)
        : service({kUid, managed, managed ? ipc::ResourceModePolicy{ipc::ResourceMode::managed, "org.custom.Consumer"}
                                          : ipc::ResourceModePolicy{}, 42},
                  {credentials, events, ids, enrolment, with_helper ? &helper : nullptr, [this] { return fake_now; },
                   [this] { return worker_running; }, &projection}),
          supervisor(wr::SupervisorPorts{
              [](aa::core::Milliseconds) -> aa::core::Result<void> { return {}; },
              [this]() -> ipc::ControlService& { return service; },
              projection,
              [this]() -> const std::vector<trust::ApprovedPhone>& { return store.phones(); },
              [this](const std::optional<wr::WiredCandidate>& last) {
                  write_sysfs();
                  return wr::find_wired_candidates(store.phones(), last, sysfs, held());
              },
              [this](const wr::WiredCandidate&) {
                  ++worker_starts;
                  worker_running = true;
                  return true;
              },
              [this] { return worker_running; },
              [this] { worker_running = false; },
              [] {},
              [this](const wr::WirelessKeep& keep, const std::optional<trust::TransportIdentity>&) {
                  ++wireless_runs;
                  if (during_wireless) during_wireless(keep);
                  return 0;
              },
              [] { return true; },
              [] {},
              [] { return true; },
              [this](const char* what, ErrorCode) { reports.emplace_back(what); },
              [this] { return fake_now; },
              {}, {}, {}, {}, {}, {},
              [this] {
                  ++unknown_scans;
                  write_sysfs();
                  return wr::find_unknown_wired(store.phones(), sysfs, held());
              },
              [this](const std::string& port, bool return_only) {
                  (return_only ? returns : probes).push_back(port);
                  probe_running = true;
                  worker_port = port;
                  if (!return_only) probe_port = port;
                  return true;
              },
              [this]() -> std::optional<std::optional<trust::WiredIdentity>> {
                  if ((probe_running && probe_hangs) || probe_returning || probe_exiting) return std::nullopt;
                  if (probe_running) {
                      // One turn later the scripted worker has switched the
                      // phone and admission has refused it.
                      probe_running = false;
                      return std::nullopt;
                  }
                  const auto refused = finish_probe();
                  if (!stuck_in_accessory) set_accessory(false, worker_port);
                  worker_port.clear();
                  return refused;
              },
              [this] {
                  // Killed and reaped: it reports nothing.
                  if (probe_running) {
                      ++probe_stops;
                      probe_exiting = probe_lingers;
                  }
                  probe_running = false;
                  probe_returning = false;
                  probe_hangs = false;
                  probe_port.clear();
                  worker_port.clear();  // the phone stays as it is
              },
              [this](const trust::WiredIdentity& identity) { return enrolment.note_refused(identity).has_value(); },
              [this] { return probe_exiting; },
              [this]() -> std::optional<trust::WiredIdentity> {
                  return probe_returning ? finish_probe() : std::nullopt;
              },
          }, fast_policy(probe_settle)) {
        EXPECT_TRUE(store.load().has_value());
        static unsigned counter = 0;
        sysfs = dir.file().parent_path() / ("sysfs-" + std::to_string(counter++));
        credentials.add_connection(owner, kUid);
        credentials.add_connection(foreign, kUid + 1);
        credentials.set_owner(name, owner);
        projection.check_ready = [] { return aa::core::Result<void>{}; };
    }

    // As in the packaged supervisor: scans skip the port a worker holds.
    [[nodiscard]] std::vector<wr::WiredCandidate> held() const {
        if (!probe_running && !probe_returning) return {};
        return {{{}, worker_port}};
    }
    // The mode of the phone the current or last worker had.
    void set_accessory(bool on, const std::string& port = "1-2") {
        const auto found = devices.find(port);
        if (found == devices.end()) return;
        found->second.vendor = on ? "18d1" : kPhone.usb_vendor_id;
        found->second.product = on ? "2d01" : kPhone.usb_product_id;
    }

    std::optional<trust::WiredIdentity> finish_probe() {
        if (probe_port.empty()) return std::nullopt;
        const auto port = std::exchange(probe_port, std::string{});
        auto found = devices.find(port);
        if (found == devices.end() || probe_finds_nothing) return std::nullopt;
        // The AOA switch: the phone re-enumerates in accessory mode.
        set_accessory(true, port);
        auto identity = kPhone;
        identity.port_context = port;
        if (aa::transport::admit_via(store)(identity)) return std::nullopt;
        return identity;
    }

    void write_sysfs() {
        std::filesystem::remove_all(sysfs);
        std::filesystem::create_directories(sysfs);
        for (const auto& [port, device] : devices) {
            const auto path = sysfs / port;
            std::filesystem::create_directories(path);
            const auto put = [&](const char* file, const std::string& value) {
                std::ofstream{path / file} << value << '\n';
            };
            put("idVendor", device.vendor);
            put("idProduct", device.product);
            put("serial", device.serial);
            put("manufacturer", device.manufacturer);
            put("product", device.model);
            put("bDeviceClass", device.device_class);
        }
    }

    void plug(const std::string& port = "1-2") {
        devices[port] = Device{kPhone.usb_vendor_id, kPhone.usb_product_id, kPhone.usb_serial,
                               kPhone.aoa_manufacturer, kPhone.aoa_model};
    }
    void unplug(const std::string& port = "1-2") { devices.erase(port); }

    void prepare() {
        // As the supervisor does at startup, before it serves the bus (its
        // --store-dir always exists).
        std::filesystem::create_directories(dir.file().parent_path());
        std::filesystem::permissions(dir.file().parent_path(), std::filesystem::perms::owner_all);
        ASSERT_TRUE(enrolment.confirm_loaded());
        ASSERT_TRUE(service.register_consumer(owner, name));
        auto& grants = *service.resource_grants();
        for (const auto kind : ipc::kAllResources) {
            ASSERT_TRUE(grants.report_baseline_clean(*grants.pending_retire_fence(kind)));
        }
        ASSERT_TRUE(service.resume_grants(owner, 42, 1));
    }

    void step(unsigned turns = 1) {
        for (unsigned i = 0; i < turns; ++i) {
            EXPECT_FALSE(supervisor.step(aa::core::Milliseconds{0}).has_value());
        }
    }
    void advance(std::chrono::milliseconds by) {
        fake_now += by;
        trust_clock.advance(aa::core::Milliseconds{by.count()});
    }

    [[nodiscard]] std::vector<aa::core::PairingRequestId> requests() const {
        std::vector<aa::core::PairingRequestId> found;
        for (const auto& event : events.events) {
            if (const auto* requested = std::get_if<ipc::PairingRequested>(&event)) found.push_back(requested->request);
        }
        return found;
    }
    // Brings a never-approved phone to the point where the consumer is asked.
    aa::core::PairingRequestId prompted() {
        plug();
        step(3);
        const auto asked = requests();
        EXPECT_EQ(asked.size(), 1U);
        return asked.empty() ? aa::core::PairingRequestId{} : asked.back();
    }
    [[nodiscard]] bool admitted() const { return aa::transport::admit_via(store)(kPhone); }
    void expect_nothing_started() const {
        EXPECT_EQ(worker_starts, 0U);
        EXPECT_EQ(wireless_runs, 0U);
        EXPECT_FALSE(service.selected_session());
    }
    // No signal or diagnostic carries the phone's raw serial or port.
    void expect_no_identifiers() const {
        for (const auto& event : events.events) {
            if (const auto* diagnostic = std::get_if<ipc::DiagnosticEmitted>(&event)) {
                EXPECT_EQ(diagnostic->event.find(kSerial), std::string_view::npos);
            }
            if (const auto* completed = std::get_if<ipc::PairingCompleted>(&event)) {
                EXPECT_EQ(completed->outcome.find(kSerial), std::string::npos);
            }
        }
        for (const auto& report : reports) EXPECT_EQ(report.find(kSerial), std::string::npos);
    }
};

TEST(ManagedWiredApproval, NeverApprovedPhonePromptsTheConsumerBeforeAnyProjection) {
    Fixture f;
    f.prepare();
    f.plug();
    f.step();
    ASSERT_EQ(f.probes.size(), 1U);
    EXPECT_EQ(f.probes[0], "1-2");
    EXPECT_TRUE(f.requests().empty());
    f.step(2);
    const auto asked = f.requests();
    ASSERT_EQ(asked.size(), 1U);
    EXPECT_EQ(f.supervisor.approval_phase("1-2"), wr::Supervisor::ApprovalPhase::prompting);
    // Nothing was approved, attached, selected or started.
    EXPECT_FALSE(f.admitted());
    EXPECT_TRUE(f.store.phones().empty());
    const auto attached = f.service.list_attached_phones(f.owner);
    ASSERT_TRUE(attached);
    EXPECT_TRUE(attached.value().empty());
    f.expect_nothing_started();

    const auto candidate = f.service.pairing_candidate(f.owner, asked[0]);
    ASSERT_TRUE(candidate);
    EXPECT_EQ(candidate.value().at("transport"), "wired");
    EXPECT_EQ(candidate.value().at("strength"), "serial-backed");
    for (const auto& [key, value] : candidate.value()) {
        EXPECT_EQ(value.find(kSerial), std::string::npos) << key;
        EXPECT_EQ(value.find("1-2"), std::string::npos) << key;
    }
    // One prompt per attachment, however long the phone stays.
    f.step(10);
    EXPECT_EQ(f.requests().size(), 1U);
    EXPECT_EQ(f.probes.size(), 1U);
    f.expect_no_identifiers();
}

TEST(ManagedWiredApproval, NoSuppressesFurtherPromptsUntilUnplugged) {
    Fixture f;
    f.prepare();
    const auto request = f.prompted();
    ASSERT_TRUE(f.service.pairing_candidate(f.owner, request));
    ASSERT_TRUE(f.service.cancel_phone_pairing(f.owner, request));
    f.step(5);
    f.advance(10s);
    f.step(5);
    EXPECT_EQ(f.requests().size(), 1U);
    EXPECT_EQ(f.probes.size(), 1U);
    EXPECT_EQ(f.supervisor.approval_phase("1-2"), wr::Supervisor::ApprovalPhase::settled);
    EXPECT_FALSE(f.admitted());
    // A short drop (re-enumeration) is not an unplug.
    f.unplug();
    f.step();
    f.advance(1s);
    f.plug();
    f.devices["1-2"].vendor = "18d1";
    f.devices["1-2"].product = "2d01";
    f.step(3);
    EXPECT_EQ(f.requests().size(), 1U);
    // Unplugged for longer than absent_reset: the next attachment is asked again.
    f.unplug();
    f.step();
    f.advance(4s);
    f.step();
    EXPECT_FALSE(f.supervisor.approval_phase("1-2"));
    f.plug();
    f.step(3);
    EXPECT_EQ(f.probes.size(), 2U);
    EXPECT_EQ(f.requests().size(), 2U);
    f.expect_nothing_started();
}

TEST(ManagedWiredApproval, YesYieldsAnApprovedPhoneIdThatStartSessionAccepts) {
    Fixture f;
    f.prepare();
    const auto request = f.prompted();
    ASSERT_TRUE(f.service.pairing_candidate(f.owner, request));
    f.expect_nothing_started();
    ASSERT_TRUE(aa::trust::test::confirm_settled(f.service, f.owner, request));
    EXPECT_EQ(f.service.pairing_outcome(f.owner, request).value(), "approved");
    EXPECT_EQ(f.events.count_opened(), 1U);
    ASSERT_EQ(f.store.phones().size(), 1U);
    const auto phone = f.store.phones()[0].phone_id;
    // Durable: a fresh load of the file admits the phone.
    trust::ApprovedPhoneStore fresh{f.dir.file()};
    ASSERT_TRUE(fresh.load());
    EXPECT_TRUE(aa::transport::admit_via(fresh)(kPhone));
    // The answer alone starts nothing.
    f.step(3);
    f.expect_nothing_started();
    const auto attached = f.service.list_attached_phones(f.owner);
    ASSERT_TRUE(attached);
    const std::vector<std::map<std::string, std::string>> expected{
        {{"phone_id", std::to_string(phone.value)}, {"transport", "wired"}}};
    EXPECT_EQ(attached.value(), expected);
    ASSERT_TRUE(f.service.start_session(f.owner, 42, "wired", phone));
    f.step();
    EXPECT_EQ(f.worker_starts, 1U);
    EXPECT_EQ(f.requests().size(), 1U);
    f.expect_no_identifiers();
}

TEST(ManagedWiredApproval, WiredPromptsNeverInvolveTheBluetoothHelper) {
    Fixture f{true, true};
    f.prepare();
    const auto yes = f.prompted();
    ASSERT_TRUE(f.service.pairing_candidate(f.owner, yes));
    ASSERT_TRUE(aa::trust::test::confirm_settled(f.service, f.owner, yes));
    EXPECT_EQ(f.service.pairing_outcome(f.owner, yes).value(), "approved");
    EXPECT_TRUE(f.admitted());
    EXPECT_EQ(f.helper.calls, 0U);

    Fixture g{true, true};
    g.prepare();
    const auto no = g.prompted();
    ASSERT_TRUE(g.service.cancel_phone_pairing(g.owner, no));
    g.advance(61s);
    g.step(3);
    EXPECT_EQ(g.helper.calls, 0U);
    for (const auto& event : g.events.events) {
        if (const auto* diagnostic = std::get_if<ipc::DiagnosticEmitted>(&event)) {
            EXPECT_NE(diagnostic->event, "phone_revocation_retirement_pending");
        }
    }
}

TEST(ManagedWiredApproval, ApprovalNotConfirmedDurableIsNeverSuccess) {
    Fixture f;
    std::filesystem::create_directories(f.dir.file().parent_path());
    std::filesystem::permissions(f.dir.file().parent_path(), std::filesystem::perms::owner_all);
    f.prepare();
    const auto request = f.prompted();
    ASSERT_TRUE(f.service.pairing_candidate(f.owner, request));
    {
        const ttest::faults::ScopedFault fault{ttest::faults::Fault::dir_fsync};
        const auto confirmed = aa::trust::test::confirm_settled(f.service, f.owner, request);
        ASSERT_FALSE(confirmed);
        EXPECT_EQ(confirmed.error().code(), ErrorCode::trust_store_not_durable);
    }
    EXPECT_EQ(f.service.pairing_outcome(f.owner, request).value(), "not_durable");
    EXPECT_EQ(f.events.count_opened(), 0U);
    for (const auto& event : f.events.events) {
        if (const auto* completed = std::get_if<ipc::PairingCompleted>(&event)) {
            EXPECT_NE(completed->outcome, "approved");
        }
    }
    f.step(3);
    EXPECT_EQ(f.requests().size(), 1U);
    f.expect_nothing_started();
}

// Review of #460 P1: the not-durable record is still in the store, but while
// its durability is unconfirmed it authorizes nothing: not listed, not
// attached, refused by StartSession. Once a later directory sync succeeds it
// counts as saved.
TEST(ManagedWiredApproval, UnconfirmedApprovalAuthorizesNothingUntilASaveIsConfirmed) {
    Fixture f;
    std::filesystem::create_directories(f.dir.file().parent_path());
    std::filesystem::permissions(f.dir.file().parent_path(), std::filesystem::perms::owner_all);
    f.prepare();
    const auto request = f.prompted();
    ASSERT_TRUE(f.service.pairing_candidate(f.owner, request));
    aa::core::PhoneId phone{};
    {
        const ttest::faults::ScopedFault fault{ttest::faults::Fault::dir_fsync};
        ASSERT_FALSE(aa::trust::test::confirm_settled(f.service, f.owner, request));
        ASSERT_EQ(f.store.phones().size(), 1U);  // committed, kept in memory
        phone = f.store.phones()[0].phone_id;
        for (int round = 0; round < 3; ++round) {
            f.step(2);
            const auto attached = f.service.list_attached_phones(f.owner);
            ASSERT_TRUE(attached);
            EXPECT_TRUE(attached.value().empty());
            const auto listed = f.service.list_phones(f.owner);
            ASSERT_TRUE(listed);
            EXPECT_TRUE(listed.value().empty());
            const auto started = f.service.start_session(f.owner, 42, "wired", phone);
            ASSERT_FALSE(started);
            EXPECT_EQ(started.error().code(), ErrorCode::ipc_malformed_request);
            f.advance(2s);  // past the retry spacing: the next list retries the sync
        }
    }
    f.step(2);
    f.expect_nothing_started();
    // The fault is gone: the next retry confirms the save.
    f.advance(2s);
    f.step(2);
    const auto attached = f.service.list_attached_phones(f.owner);
    ASSERT_TRUE(attached);
    ASSERT_EQ(attached.value().size(), 1U);
    EXPECT_EQ(attached.value()[0].at("phone_id"), std::to_string(phone.value));
    ASSERT_TRUE(f.service.start_session(f.owner, 42, "wired", phone));
    f.step();
    EXPECT_EQ(f.worker_starts, 1U);
    EXPECT_EQ(f.service.pairing_outcome(f.owner, request).value(), "not_durable");  // never rewritten
}

// After a restart the managed directory does not trust wired records it loaded
// until one directory sync succeeds; standalone enrolment is unchanged.
TEST(ManagedWiredApproval, RestartLoadedRecordsWaitForAConfirmedSave) {
    ttest::TempStoreDir dir;
    std::filesystem::create_directories(dir.file().parent_path());
    std::filesystem::permissions(dir.file().parent_path(), std::filesystem::perms::owner_all);
    {
        trust::ApprovedPhoneStore first{dir.file()};
        ASSERT_TRUE(first.load());
        ASSERT_TRUE(first.approve(trust::TransportIdentity{kPhone}));
    }
    trust::ApprovedPhoneStore store{dir.file()};
    ASSERT_TRUE(store.load());
    ttest::ManualClock clock{};
    trust::PairingPolicy policy{store, clock};
    aa::app::WiredEnrolment managed{store, clock, policy, policy};
    ipc::test::RecordingPhoneDirectory after{};
    aa::app::WiredEnrolment standalone{store, clock, after};
    {
        // The startup confirmation (before the bus is served) fails.
        const ttest::faults::ScopedFault fault{ttest::faults::Fault::dir_fsync};
        EXPECT_FALSE(managed.confirm_loaded());
        const auto rows = managed.list_phones();
        ASSERT_TRUE(rows);
        EXPECT_TRUE(rows.value().empty());
        const auto unchanged = standalone.list_phones();
        ASSERT_TRUE(unchanged);
        EXPECT_EQ(unchanged.value().size(), 1U);
    }
    // Retried only after kConfirmRetry.
    EXPECT_TRUE(managed.list_phones().value().empty());
    clock.advance(aa::core::Milliseconds{2'000});
    const auto rows = managed.list_phones();
    ASSERT_TRUE(rows);
    ASSERT_EQ(rows.value().size(), 1U);
    EXPECT_EQ(rows.value()[0].at("transport"), "wired");
}

// Review of #460 round 2: after a startup confirmation that succeeded, the
// control loop's list_phones() never syncs (a slow disk cannot delay it).
TEST(ManagedWiredApproval, SuccessfulStartupConfirmationLeavesNoSyncOnTheControlLoop) {
    ttest::TempStoreDir dir;
    std::filesystem::create_directories(dir.file().parent_path());
    std::filesystem::permissions(dir.file().parent_path(), std::filesystem::perms::owner_all);
    {
        trust::ApprovedPhoneStore first{dir.file()};
        ASSERT_TRUE(first.load());
        ASSERT_TRUE(first.approve(trust::TransportIdentity{kPhone}));
    }
    trust::ApprovedPhoneStore store{dir.file()};
    ASSERT_TRUE(store.load());
    ttest::ManualClock clock{};
    trust::PairingPolicy policy{store, clock};
    aa::app::WiredEnrolment managed{store, clock, policy, policy};
    unsigned syncs = 0;
    ttest::faults::set_observer([&syncs] { ++syncs; });
    EXPECT_TRUE(managed.confirm_loaded());
    EXPECT_EQ(syncs, 1U);
    for (int i = 0; i < 5; ++i) {
        clock.advance(aa::core::Milliseconds{2'000});
        const auto rows = managed.list_phones();
        ASSERT_TRUE(rows);
        EXPECT_EQ(rows.value().size(), 1U);
    }
    EXPECT_EQ(syncs, 1U);
    ttest::faults::set_observer({});
}

// Review of #460 round 2: a forget that fails before the file is replaced
// leaves the record in the store, still unconfirmed and still unauthorized.
TEST(ManagedWiredApproval, FailedForgetKeepsAnUnconfirmedRecordUnauthorized) {
    Fixture f;
    std::filesystem::create_directories(f.dir.file().parent_path());
    std::filesystem::permissions(f.dir.file().parent_path(), std::filesystem::perms::owner_all);
    f.prepare();
    const auto request = f.prompted();
    ASSERT_TRUE(f.service.pairing_candidate(f.owner, request));
    {
        const ttest::faults::ScopedFault fault{ttest::faults::Fault::dir_fsync};
        ASSERT_FALSE(aa::trust::test::confirm_settled(f.service, f.owner, request));
    }
    ASSERT_EQ(f.store.phones().size(), 1U);
    const auto phone = f.store.phones()[0].phone_id;
    {
        const ttest::faults::ScopedFault fault{ttest::faults::Fault::renameat};
        EXPECT_FALSE(f.service.forget_phone(f.owner, phone));
    }
    ASSERT_EQ(f.store.phones().size(), 1U);  // the removal never landed
    // Inside the retry spacing nothing re-confirms it: still not authorized.
    const auto listed = f.service.list_phones(f.owner);
    ASSERT_TRUE(listed);
    EXPECT_TRUE(listed.value().empty());
    f.step(2);
    const auto attached = f.service.list_attached_phones(f.owner);
    ASSERT_TRUE(attached);
    EXPECT_TRUE(attached.value().empty());
    EXPECT_FALSE(f.service.start_session(f.owner, 42, "wired", phone));
    f.expect_nothing_started();
}

// Review of #460 P2: nothing probes between ReleaseAll and ResumeGrants, a
// running probe is stopped and reaped, and the release is not reported
// complete while it still runs.
TEST(ManagedWiredApproval, ReleaseAllStopsAndFencesProbesUntilResumeGrants) {
    Fixture f;
    f.prepare();
    f.probe_hangs = true;
    f.plug();
    f.step();
    ASSERT_EQ(f.probes.size(), 1U);
    ASSERT_TRUE(f.probe_running);
    const auto released = f.service.release_all(f.owner, 42, 5000, "sleep");
    ASSERT_TRUE(released);
    EXPECT_NE(released.value().at("outcome"), "released");
    EXPECT_NE(released.value().at("revoking").find("transport"), std::string::npos);
    f.step();
    EXPECT_FALSE(f.probe_running);
    EXPECT_EQ(f.probe_stops, 1U);
    const auto after = f.service.get_resources(f.owner);
    ASSERT_TRUE(after);
    EXPECT_EQ(after.value().at("barrier.outcome"), "released");
    // Raised barrier: no probe, however long the phone stays.
    f.step(5);
    f.advance(10s);
    f.step(5);
    EXPECT_EQ(f.probes.size(), 1U);
    EXPECT_TRUE(f.requests().empty());
    const auto barrier = std::stoull(released.value().at("barrier"));
    ASSERT_TRUE(f.service.resume_grants(f.owner, 42, barrier));
    f.step(3);
    EXPECT_EQ(f.probes.size(), 2U);
    EXPECT_EQ(f.requests().size(), 1U);
    f.expect_nothing_started();
}

// #520: a killed probe the kernel still holds counts as transport, and nothing
// scans USB or probes again until it is gone.
TEST(ManagedWiredApproval, AProbeThatIsSlowToExitIsReportedAndBlocksTheNextOne) {
    for (const bool timed_out : {false, true}) {
        SCOPED_TRACE(timed_out);
        Fixture f;
        f.prepare();
        f.probe_hangs = true;
        f.probe_lingers = true;
        f.plug();
        f.step();
        ASSERT_TRUE(f.probe_running);
        if (timed_out) {
            f.advance(21s);
            f.step();
            ASSERT_TRUE(f.probe_exiting);
        }
        const auto released = f.service.release_all(f.owner, 42, 5000, "sleep");
        ASSERT_TRUE(released);
        const auto barrier = std::stoull(released.value().at("barrier"));
        f.step();
        ASSERT_TRUE(f.probe_exiting);
        EXPECT_EQ(f.probe_stops, 1U);
        ASSERT_TRUE(f.service.resume_grants(f.owner, 42, barrier));
        f.plug("1-3");
        const auto scans = f.unknown_scans;
        f.step(5);
        EXPECT_EQ(f.probes.size(), 1U);
        EXPECT_EQ(f.unknown_scans, scans);
        const auto again = f.service.release_all(f.owner, 42, 5000, "sleep");
        ASSERT_TRUE(again);
        EXPECT_NE(again.value().at("revoking").find("transport"), std::string::npos);

        f.probe_exiting = false;
        f.step();
        EXPECT_EQ(f.service.get_resources(f.owner).value().at("barrier.outcome"), "released");
        ASSERT_TRUE(f.service.resume_grants(f.owner, 42, std::stoull(again.value().at("barrier"))));
        f.step();
        EXPECT_EQ(f.probes.size(), 2U);
    }
}

TEST(ManagedWiredApproval, OpenPromptSurvivesReleaseAllButNoNewPromptOpens) {
    Fixture f;
    f.prepare();
    const auto request = f.prompted();
    f.devices["1-3"] = Device{"18d1", "4ee7", "OTHERFIXTURE", "x", "y"};
    const auto released = f.service.release_all(f.owner, 42, 5000, "sleep");
    ASSERT_TRUE(released);
    EXPECT_EQ(released.value().at("outcome"), "released");
    f.step(5);
    EXPECT_EQ(f.probes.size(), 1U);  // 1-3 waits for ResumeGrants
    EXPECT_EQ(f.service.pairing_outcome(f.owner, request).value(), "pending");
    // A yes during the barrier only writes the approval; nothing can start.
    ASSERT_TRUE(f.service.pairing_candidate(f.owner, request));
    ASSERT_TRUE(aa::trust::test::confirm_settled(f.service, f.owner, request));
    f.step(2);
    const auto phone = f.store.phones().at(0).phone_id;
    EXPECT_FALSE(f.service.start_session(f.owner, 42, "wired", phone));
    f.expect_nothing_started();
    ASSERT_TRUE(f.service.resume_grants(f.owner, 42, std::stoull(released.value().at("barrier"))));
    f.step(3);
    EXPECT_EQ(f.probes.size(), 2U);
    EXPECT_TRUE(f.service.start_session(f.owner, 42, "wired", phone));
}

TEST(ManagedWiredApproval, ConsumerLossAndShutdownStopARunningProbe) {
    Fixture f;
    f.prepare();
    f.probe_hangs = true;
    f.plug();
    f.step();
    ASSERT_TRUE(f.probe_running);
    ASSERT_TRUE(f.service.unregister_consumer(f.owner));
    f.step();
    EXPECT_FALSE(f.probe_running);
    EXPECT_EQ(f.probe_stops, 1U);

    Fixture g;
    g.prepare();
    g.probe_hangs = true;
    g.plug();
    g.step();
    ASSERT_TRUE(g.probe_running);
    g.supervisor.stop_approval();
    EXPECT_FALSE(g.probe_running);
    EXPECT_EQ(g.probe_stops, 1U);
    const auto resources = g.service.get_resources(g.owner);
    ASSERT_TRUE(resources);
    EXPECT_EQ(resources.value().at("barrier.outcome"), "released");
}

TEST(ManagedWiredApproval, NothingIsApprovedOrStartedWithoutAnAnswer) {
    Fixture f;
    f.prepare();
    const auto request = f.prompted();
    // The consumer never answers: the request expires and writes nothing.
    f.advance(61s);
    f.service.refresh_consumer_owner();
    f.step(3);
    EXPECT_EQ(f.service.pairing_outcome(f.owner, request).value(), "expired");
    EXPECT_EQ(f.supervisor.approval_phase("1-2"), wr::Supervisor::ApprovalPhase::settled);
    EXPECT_FALSE(f.admitted());
    EXPECT_TRUE(f.store.phones().empty());
    EXPECT_EQ(f.requests().size(), 1U);
    f.expect_nothing_started();
    // A late yes changes nothing.
    EXPECT_FALSE(aa::trust::test::confirm_settled(f.service, f.owner, request));
    EXPECT_FALSE(f.admitted());
}

TEST(ManagedWiredApproval, StaleForeignAndDuplicateAnswersChangeNothing) {
    Fixture f;
    f.prepare();
    const auto request = f.prompted();
    // Foreign: another connection (other uid, not the name owner).
    EXPECT_FALSE(f.service.pairing_candidate(f.foreign, request));
    EXPECT_FALSE(aa::trust::test::confirm_settled(f.service, f.foreign, request));
    EXPECT_FALSE(f.service.cancel_phone_pairing(f.foreign, request));
    EXPECT_FALSE(f.admitted());
    EXPECT_EQ(f.service.pairing_outcome(f.owner, request).value(), "pending");
    // Unknown id: nothing.
    EXPECT_FALSE(aa::trust::test::confirm_settled(f.service, f.owner, aa::core::PairingRequestId{request.value + 1000}));
    // Consumer-opened requests stay refused in managed mode.
    EXPECT_FALSE(f.service.request_add_phone(f.owner));
    // Duplicate: the second yes after a durable approval writes nothing more.
    ASSERT_TRUE(f.service.pairing_candidate(f.owner, request));
    ASSERT_TRUE(aa::trust::test::confirm_settled(f.service, f.owner, request));
    EXPECT_FALSE(aa::trust::test::confirm_settled(f.service, f.owner, request));
    // Closing the window afterwards keeps the one approval.
    EXPECT_TRUE(f.service.cancel_phone_pairing(f.owner, request));
    EXPECT_EQ(f.store.phones().size(), 1U);
    EXPECT_EQ(f.service.pairing_outcome(f.owner, request).value(), "approved");
    f.expect_nothing_started();
}

TEST(ManagedWiredApproval, UnplugClosesAPendingPromptAndAStaleYesApprovesNothing) {
    Fixture f;
    f.prepare();
    const auto request = f.prompted();
    ASSERT_TRUE(f.service.pairing_candidate(f.owner, request));
    f.unplug();
    f.step();
    f.advance(4s);
    f.step();
    EXPECT_EQ(f.service.pairing_outcome(f.owner, request).value(), "cancelled");
    EXPECT_FALSE(aa::trust::test::confirm_settled(f.service, f.owner, request));
    EXPECT_FALSE(f.admitted());
    EXPECT_TRUE(f.store.phones().empty());
    f.expect_nothing_started();
}

TEST(ManagedWiredApproval, YesBeforeTheCandidateWasShownApprovesNothing) {
    Fixture f;
    f.prepare();
    const auto request = f.prompted();
    EXPECT_FALSE(aa::trust::test::confirm_settled(f.service, f.owner, request));
    EXPECT_FALSE(f.admitted());
    f.step(3);
    EXPECT_EQ(f.requests().size(), 1U);
    EXPECT_EQ(f.supervisor.approval_phase("1-2"), wr::Supervisor::ApprovalPhase::settled);
}

TEST(ManagedWiredApproval, ConsumerLossIsNotAnAnswerAndTheNextConsumerIsAsked) {
    Fixture f;
    f.prepare();
    const auto first = f.prompted();
    ASSERT_TRUE(f.service.unregister_consumer(f.owner));
    EXPECT_EQ(f.service.recorded_pairing_outcome(first), "cancelled");
    f.step(3);
    EXPECT_EQ(f.requests().size(), 1U);  // nobody to ask
    EXPECT_EQ(f.supervisor.approval_phase("1-2"), wr::Supervisor::ApprovalPhase::candidate);
    ASSERT_TRUE(f.service.register_consumer(f.owner, f.name));
    // A new registration starts behind the barrier: no prompt before ResumeGrants.
    f.step(2);
    EXPECT_EQ(f.requests().size(), 1U);
    const auto resources = f.service.get_resources(f.owner);
    ASSERT_TRUE(resources);
    ASSERT_TRUE(f.service.resume_grants(f.owner, 42, std::stoull(resources.value().at("barrier"))));
    f.step(2);
    ASSERT_EQ(f.requests().size(), 2U);
    EXPECT_NE(f.requests().back(), first);
    EXPECT_EQ(f.probes.size(), 1U);
    ASSERT_TRUE(f.service.pairing_candidate(f.owner, f.requests().back()));
    ASSERT_TRUE(aa::trust::test::confirm_settled(f.service, f.owner, f.requests().back()));
    EXPECT_TRUE(f.admitted());
}

TEST(ManagedWiredApproval, NoProbeWithoutAConsumerAndNonPhonesAreProbedOnce) {
    Fixture f;
    f.plug();
    f.step(3);
    EXPECT_TRUE(f.probes.empty());
    f.prepare();
    f.probe_finds_nothing = true;
    f.step(3);
    ASSERT_EQ(f.probes.size(), 1U);
    EXPECT_EQ(f.supervisor.approval_phase("1-2"), wr::Supervisor::ApprovalPhase::no_candidate);
    f.step(5);
    EXPECT_EQ(f.probes.size(), 1U);
    EXPECT_TRUE(f.requests().empty());
}

// #539: the phone keeps the car session a probe makes it open until the probe
// has returned it to phone mode, and drops the next Wi-Fi session with it.
struct WirelessFixture final : Fixture {
    explicit WirelessFixture(std::chrono::milliseconds settle = 0ms) : Fixture(true, false, settle) {}

    // The A26 of the report: approved for Wi-Fi, never over USB.
    void approve_wireless() { ASSERT_TRUE(store.approve(trust::TransportIdentity{phone})); }
    void select_wireless() {
        ASSERT_TRUE(service.grant_resource(owner, 42, "wifi", 0, 0, {}));
        ASSERT_TRUE(service.grant_resource(owner, 42, "bluetooth", 0, 0, {}));
        ASSERT_TRUE(service.start_session(owner, 42, "wireless", store.phones().front().phone_id));
    }
    const trust::WirelessIdentity phone{"12:34:56:78:9A:BC", "12:34:56:78:9A:BD"};
};

TEST(ManagedWiredApproval, NoProbeWhileWirelessIsSelectedSetUpOrLiveAndOneAfterwards) {
    WirelessFixture f;
    f.approve_wireless();
    f.prepare();
    f.select_wireless();
    f.plug();
    f.during_wireless = [&](const wr::WirelessKeep& keep) {
        for (const bool live : {false, true}) {
            for (int i = 0; i < 3; ++i) {
                f.advance(20s);
                EXPECT_TRUE(keep(f.service.state(),
                                 live ? std::optional<trust::TransportIdentity>{f.phone} : std::nullopt));
            }
        }
        EXPECT_TRUE(f.probes.empty());
    };
    f.step();
    EXPECT_EQ(f.wireless_runs, 1U);
    f.step(3);
    EXPECT_EQ(f.probes.size(), 1U);
    EXPECT_EQ(f.requests().size(), 1U);
}

TEST(ManagedWiredApproval, WirelessWaitsUntilARunningProbeHasReturnedThePhone) {
    WirelessFixture f;
    f.approve_wireless();
    f.prepare();
    f.plug();
    f.probe_hangs = true;
    f.step();
    ASSERT_TRUE(f.probe_running);
    f.select_wireless();
    f.step(3);
    EXPECT_EQ(f.wireless_runs, 0U);
    // The consumer is asked at once; the phone is not back yet.
    f.probe_running = f.probe_hangs = false;
    f.probe_returning = true;
    f.step(3);
    EXPECT_EQ(f.requests().size(), 1U);
    EXPECT_EQ(f.wireless_runs, 0U);
    EXPECT_EQ(f.probe_stops, 0U);
    f.probe_returning = false;
    f.step();
    EXPECT_EQ(f.wireless_runs, 1U);
    EXPECT_EQ(f.probes.size(), 1U);
}

TEST(ManagedWiredApproval, AProbeThatNeverEndsHoldsWirelessOnlyUntilItsTimeout) {
    WirelessFixture f;
    f.approve_wireless();
    f.prepare();
    f.plug();
    f.probe_hangs = true;
    f.step();
    f.select_wireless();
    f.advance(19s);
    f.step();
    EXPECT_EQ(f.wireless_runs, 0U);
    f.advance(2s);
    f.step(2);
    EXPECT_EQ(f.probe_stops, 1U);
    EXPECT_EQ(f.wireless_runs, 1U);
}

// A probe that ReleaseAll stops after the switch, then a resume.
void cut_probe_short(WirelessFixture& f, bool asked) {
    f.approve_wireless();
    f.prepare();
    f.plug();
    f.probe_hangs = true;
    f.step();
    ASSERT_EQ(f.probes.size(), 1U);
    f.set_accessory(true);
    f.probe_running = !asked;
    f.probe_returning = asked;
    f.step();
    EXPECT_EQ(f.requests().size(), asked ? 1U : 0U);
    const auto released = f.service.release_all(f.owner, 42, 5000, "sleep");
    ASSERT_TRUE(released);
    f.step();
    EXPECT_EQ(f.service.get_resources(f.owner).value().at("barrier.outcome"), "released");
    ASSERT_TRUE(f.service.resume_grants(f.owner, 42, std::stoull(released.value().at("barrier"))));
}

TEST(ManagedWiredApproval, APhoneAProbeCutShortLeftInAccessoryModeIsReturnedBeforeWireless) {
    for (const bool asked : {false, true}) {
        SCOPED_TRACE(asked);
        WirelessFixture f{5s};
        cut_probe_short(f, asked);
        f.select_wireless();
        f.step();
        EXPECT_EQ(f.returns.size(), 1U);
        EXPECT_EQ(f.wireless_runs, 0U);
        f.step(3);
        EXPECT_EQ(f.wireless_runs, 1U);
        EXPECT_EQ(f.probes.size(), 1U);
        f.advance(10s);
        f.step(4);
        f.advance(10s);
        f.step(4);
        // Asked once in either case; one return is enough.
        EXPECT_EQ(f.probes.size(), asked ? 1U : 2U);
        EXPECT_EQ(f.requests().size(), 1U);
        EXPECT_EQ(f.returns.size(), 1U);
    }
}

TEST(ManagedWiredApproval, NothingFollowsUpAProbeCutShortWhenItsPhoneIsNoLongerThere) {
    const auto approved = trust::WiredIdentity{"04e8", "6860", "OTHERPHONE", "samsung", "SM-FIXTURE", "OTHERPHONE", "1-2"};
    for (const std::string now : {"gone", "swapped for an approved phone", "in phone mode"}) {
        SCOPED_TRACE(now);
        WirelessFixture f{5s};
        cut_probe_short(f, false);
        if (now == "gone") f.unplug();
        if (now == "in phone mode") f.set_accessory(false);
        if (now == "swapped for an approved phone") {
            ASSERT_TRUE(f.store.approve(trust::TransportIdentity{approved}));
            f.set_accessory(false);
            f.devices["1-2"].serial = approved.usb_serial;
        }
        f.select_wireless();
        f.step();
        EXPECT_EQ(f.probes.size(), 1U);
        EXPECT_TRUE(f.returns.empty());
        EXPECT_EQ(f.wireless_runs, 1U);
    }
}

TEST(ManagedWiredApproval, APhoneAnEarlierRunLeftInAccessoryModeIsReturnedOnceThenProbed) {
    for (const bool stuck : {false, true}) {
        SCOPED_TRACE(stuck);
        WirelessFixture f{5s};
        f.approve_wireless();
        f.prepare();
        f.plug();
        f.set_accessory(true);
        f.stuck_in_accessory = stuck;
        f.select_wireless();
        f.step();
        EXPECT_EQ(f.returns.size(), 1U);
        EXPECT_EQ(f.wireless_runs, 0U);
        f.step(3);
        EXPECT_EQ(f.wireless_runs, 1U);
        EXPECT_TRUE(f.probes.empty());
        for (int i = 0; i < 3; ++i) {
            f.advance(5s);
            f.step(4);
        }
        EXPECT_EQ(f.returns.size(), 1U);
        EXPECT_EQ(f.requests().size(), stuck ? 0U : 1U);
        EXPECT_EQ(f.probes.size(), stuck ? 0U : 1U);
    }
}

TEST(ManagedWiredApproval, ProbesLeaveAConsumerTimeToStartWirelessButIdleGrantsDoNotStopThem) {
    WirelessFixture f{5s};
    f.step();
    f.prepare();
    f.plug();
    ASSERT_TRUE(f.service.grant_resource(f.owner, 42, "wifi", 0, 0, {}));
    ASSERT_TRUE(f.service.grant_resource(f.owner, 42, "bluetooth", 0, 0, {}));
    f.advance(4s);
    f.step();
    EXPECT_TRUE(f.probes.empty());
    f.advance(1s);
    f.step(3);
    EXPECT_EQ(f.probes.size(), 1U);
    EXPECT_EQ(f.requests().size(), 1U);
}

TEST(ManagedWiredApproval, AQuickYesStartsWiredOnlyOnceTheProbeIsGone) {
    Fixture f;
    f.prepare();
    f.plug();
    f.step();
    f.probe_running = false;
    f.probe_returning = true;
    f.step();
    ASSERT_EQ(f.requests().size(), 1U);
    const auto request = f.requests().front();
    ASSERT_TRUE(f.service.pairing_candidate(f.owner, request));
    ASSERT_TRUE(aa::trust::test::confirm_settled(f.service, f.owner, request));
    ASSERT_TRUE(f.service.start_session(f.owner, 42, "wired", f.store.phones().front().phone_id));
    f.step(3);
    EXPECT_EQ(f.worker_starts, 0U);
    f.probe_returning = false;
    f.step(2);
    EXPECT_EQ(f.worker_starts, 1U);
}

TEST(ManagedWiredApproval, StandaloneNeverProbesOrPrompts) {
    Fixture f{false};
    ASSERT_TRUE(f.service.register_consumer(f.owner, f.name));
    f.plug();
    f.step(5);
    EXPECT_TRUE(f.probes.empty());
    EXPECT_TRUE(f.requests().empty());
    const auto opened = f.service.open_wired_prompt();
    ASSERT_FALSE(opened);
    EXPECT_EQ(opened.error().code(), ErrorCode::session_illegal_transition);
}

TEST(ManagedWiredApproval, CandidateRecordRoundTripsAndRejectsMalformedRecords) {
    const auto record = aa::tools::encode_enrol_candidate(kPhone);
    EXPECT_EQ(record.find(kSerial), std::string::npos);  // hex, never plain text
    EXPECT_EQ(aa::tools::decode_enrol_candidate(record), kPhone);
    EXPECT_FALSE(aa::tools::decode_enrol_candidate(""));
    EXPECT_FALSE(aa::tools::decode_enrol_candidate(record + "\n00"));
    EXPECT_FALSE(aa::tools::decode_enrol_candidate(record.substr(0, record.size() - 1)));
    EXPECT_FALSE(aa::tools::decode_enrol_candidate("aa-enrol-candidate-v1\nzz\n\n\n\n\n\n"));
    EXPECT_TRUE(aa::tools::decode_enrol_candidate("aa-enrol-candidate-v1\n\n\n\n\n\n\n"));
    int pair[2];
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_SEQPACKET, 0, pair), 0);
    ASSERT_TRUE(aa::tools::send_enrol_candidate(pair[1], kPhone));
    EXPECT_EQ(aa::tools::receive_enrol_candidate(pair[0]), kPhone);
    EXPECT_FALSE(aa::tools::receive_enrol_candidate(pair[0]));
    ::close(pair[0]);
    ::close(pair[1]);
}

TEST(ManagedWiredApproval, UnknownScanSkipsHubsSerialLessAndApprovedDevices) {
    Fixture f;
    f.plug("1-2");
    f.devices["1-3"] = Device{"1d6b", "0002", "hubserial", "", "", "09"};
    f.devices["1-4"] = Device{"046d", "c52b", "", "", ""};
    f.devices["1-5"] = Device{"046d", "c52b", "DONGLE", "", ""};
    f.write_sysfs();
    auto unknown = wr::find_unknown_wired(f.store.phones(), f.sysfs);
    ASSERT_EQ(unknown.size(), 2U);
    EXPECT_EQ(unknown[0].port, "1-2");
    EXPECT_EQ(unknown[1].port, "1-5");
    auto approved = kPhone;
    ASSERT_TRUE(f.store.approve(trust::TransportIdentity{approved}));
    unknown = wr::find_unknown_wired(f.store.phones(), f.sysfs);
    ASSERT_EQ(unknown.size(), 1U);
    EXPECT_EQ(unknown[0].port, "1-5");
}

} // namespace
