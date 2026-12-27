// SPDX-License-Identifier: GPL-3.0-or-later
// #90: an approval whose trust-file write is held back by a stalled disk. It is
// never reported as saved before it is, other calls are served meanwhile, and a
// revocation is neither lost nor undone, also when the receiver is killed.
#include <aa/ipc/ControlService.hpp>
#include <aa/trust/PairingPolicy.hpp>
#include <aa/trust/Store.hpp>

#include "../dbus/fakes.hpp"
#include "fakes.hpp"
#include "syscall_faults.hpp"

#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

namespace {

namespace trust = aa::trust;
namespace test = aa::trust::test;
namespace faults = aa::trust::test::faults;
using aa::ErrorCode;
using aa::ipc::BusName;
using namespace std::chrono_literals;

const trust::WiredIdentity kRevoked{"04e8", "6860", "SERIAL-REVOKED", "Samsung", "Galaxy", "AOA-1", "1-2.1"};
const trust::WiredIdentity kKept{"04e8", "6860", "SERIAL-KEPT", "Samsung", "Galaxy", "AOA-2", "1-2.2"};

struct Fixture final {
    test::TempStoreDir dir{};
    trust::ApprovedPhoneStore store{dir.file()};
    test::ManualClock clock{};
    std::optional<trust::PairingPolicy> policy{std::in_place, store, clock};
    aa::ipc::test::FakePeerCredentials credentials{};
    aa::ipc::test::RecordingEventSink events{};
    aa::ipc::test::SequencePairingIds ids{};
    std::optional<aa::ipc::ControlService> service{};
    const BusName caller{":1.10"};
    const BusName name{"org.custom.ConsumerA"};

    Fixture() {
        // An existing private directory: a write is then fsync, renameat, fsync.
        std::filesystem::create_directories(dir.file().parent_path());
        std::filesystem::permissions(dir.file().parent_path(), std::filesystem::perms::owner_all);
        EXPECT_TRUE(store.load().has_value());
        service.emplace(aa::ipc::ControlServiceConfig{1000},
                        aa::ipc::ControlServiceDeps{credentials, events, ids, *policy});
        credentials.add_connection(caller, 1000);
        credentials.set_owner(name, caller);
        EXPECT_TRUE(service->register_consumer(caller, name).has_value());
    }

    aa::core::PairingRequestId request(const trust::TransportIdentity& phone) {
        policy->note_candidate(phone);
        const auto issued = service->request_add_phone(caller);
        EXPECT_TRUE(issued.has_value());
        return issued ? issued.value() : aa::core::PairingRequestId{};
    }
    // The answer to a yes, which must come well inside a client's 2 s reply deadline.
    ErrorCode confirm(aa::core::PairingRequestId id) {
        const auto start = std::chrono::steady_clock::now();
        const auto confirmed = service->confirm_phone_pairing(caller, id);
        EXPECT_LT(std::chrono::steady_clock::now() - start, 1500ms);
        return confirmed ? ErrorCode{} : confirmed.error().code();
    }
    std::string outcome(aa::core::PairingRequestId id) {
        return service->pairing_outcome(caller, id).value();
    }
    void settle() {
        for (int turn = 0; service->approval_pending() && turn < 1000; ++turn) {
            std::this_thread::sleep_for(5ms);
            service->refresh_consumer_owner();
        }
        EXPECT_FALSE(service->approval_pending());
    }
    std::vector<std::string> completed() const {
        std::vector<std::string> outcomes;
        for (const auto& event : events.events)
            if (const auto* done = std::get_if<aa::ipc::PairingCompleted>(&event)) outcomes.push_back(done->outcome);
        return outcomes;
    }
};

bool approves(const trust::ApprovedPhoneStore& store, const trust::TransportIdentity& phone) {
    return store.lookup(test::identity_of(phone)) == trust::Decision::approved;
}
// What a receiver started now would load.
bool on_disk(const Fixture& f, const trust::TransportIdentity& phone) {
    trust::ApprovedPhoneStore fresh{f.dir.file()};
    EXPECT_TRUE(fresh.load().has_value());
    return approves(fresh, phone);
}

TEST(SlowApproval, IsPendingUntilTheWriteHasEnded) {
    Fixture f;
    const auto kept = f.store.approve(trust::TransportIdentity{kKept});
    ASSERT_TRUE(kept.has_value());
    const auto other = f.request(test::kWireless);
    const auto id = f.request(test::kWired);
    faults::ScopedStall disk;
    ASSERT_EQ(f.confirm(id), ErrorCode::trust_approval_pending);

    // Nothing says approved, in memory, over the control API or on disk.
    EXPECT_EQ(f.outcome(id), "pending");
    EXPECT_TRUE(f.completed().empty());
    EXPECT_FALSE(approves(f.store, test::kWired));
    EXPECT_EQ(f.service->list_phones(f.caller).value().size(), 1U);
    EXPECT_FALSE(on_disk(f, test::kWired));
    EXPECT_EQ(f.events.count_opened(), 0U);

    // The yes is spent; what would race the write is refused, not queued or lost.
    EXPECT_EQ(f.service->cancel_phone_pairing(f.caller, id).error().code(), ErrorCode::trust_approval_pending);
    EXPECT_EQ(f.confirm(other), ErrorCode::ipc_queue_full);
    EXPECT_EQ(f.service->forget_phone(f.caller, kept.value()).error().code(), ErrorCode::ipc_queue_full);
    EXPECT_TRUE(approves(f.store, kKept));

    disk.release();
    f.settle();
    EXPECT_EQ(f.outcome(id), "approved");
    EXPECT_EQ(f.completed(), std::vector<std::string>{"approved"});
    EXPECT_TRUE(approves(f.store, test::kWired));
    EXPECT_TRUE(on_disk(f, test::kWired));

    // The refused calls work now.
    (void)f.service->forget_phone(f.caller, kept.value());
    EXPECT_FALSE(on_disk(f, kKept));
    ASSERT_TRUE(f.service->cancel_phone_pairing(f.caller, id).has_value());  // close the window
    EXPECT_EQ(f.confirm(other), ErrorCode{});
    EXPECT_TRUE(on_disk(f, test::kWireless));
}

TEST(SlowApproval, FailedAndNotDurableWritesAreReportedAsSuch) {
    for (const auto& [fault, expected, stored] :
         {std::tuple{faults::Fault::temp_fsync, "failed", false},
          std::tuple{faults::Fault::renameat, "failed", false},
          std::tuple{faults::Fault::dir_fsync, "not_durable", true}}) {
        Fixture f;
        const auto id = f.request(test::kWired);
        const faults::ScopedFault armed{fault};
        faults::ScopedStall disk;
        ASSERT_EQ(f.confirm(id), ErrorCode::trust_approval_pending);
        disk.release();
        f.settle();
        EXPECT_EQ(f.outcome(id), expected);
        EXPECT_EQ(f.completed(), std::vector<std::string>{expected});
        EXPECT_EQ(approves(f.store, test::kWired), stored) << expected;
        EXPECT_EQ(on_disk(f, test::kWired), stored) << expected;
    }
}

// A forget that a worker already wrote, but the owner has not applied yet, when
// the approval copies the store. It is final: the approval's own write leaves
// that phone out, and memory follows.
TEST(SlowApproval, NeverUndoesAForgetThatHasLanded) {
    Fixture f;
    const auto phone = f.store.approve(trust::TransportIdentity{kRevoked});
    ASSERT_TRUE(phone.has_value());
    const auto id = f.request(test::kWired);
    const auto forget = f.store.prepare_forget(phone.value());
    ASSERT_TRUE(forget.has_value());
    const auto written = trust::ApprovedPhoneStore::write_prepared(forget.value());
    ASSERT_TRUE(written.has_value());
    {
        faults::ScopedStall disk;
        ASSERT_EQ(f.confirm(id), ErrorCode::trust_approval_pending);
        EXPECT_TRUE(f.store.apply_forget(forget.value(), written).has_value());
        EXPECT_FALSE(approves(f.store, kRevoked));
    }
    f.settle();
    EXPECT_EQ(f.outcome(id), "approved");
    EXPECT_FALSE(approves(f.store, kRevoked));
    EXPECT_FALSE(on_disk(f, kRevoked));
    EXPECT_TRUE(approves(f.store, test::kWired));
    EXPECT_TRUE(on_disk(f, test::kWired));
}

// The stall holds a forget's write, for longer than the owner would wait for it,
// while another phone is approved. Both take effect, in memory and on disk.
TEST(SlowApproval, WaitsForAForgetThatIsBeingWritten) {
    Fixture f;
    const auto phone = f.store.approve(trust::TransportIdentity{kRevoked});
    ASSERT_TRUE(phone.has_value());
    const auto id = f.request(test::kWired);
    const auto forget = f.store.prepare_forget(phone.value());
    ASSERT_TRUE(forget.has_value());
    std::atomic<bool> entered{false};
    std::atomic<bool> held{true};
    faults::set_observer([&] {
        entered = true;
        while (held) std::this_thread::sleep_for(1ms);
    });
    aa::core::Result<void> written{};
    std::thread forgetting([&] { written = trust::ApprovedPhoneStore::write_prepared(forget.value()); });
    while (!entered) std::this_thread::sleep_for(1ms);
    EXPECT_EQ(f.confirm(id), ErrorCode::trust_approval_pending);
    std::this_thread::sleep_for(trust::ApprovedPhoneStore::kOwnerWriteWait + 200ms);
    EXPECT_EQ(f.outcome(id), "pending");
    held = false;
    forgetting.join();
    faults::set_observer({});
    ASSERT_TRUE(written.has_value());
    EXPECT_TRUE(f.store.apply_forget(forget.value(), written).has_value());
    f.settle();
    EXPECT_EQ(f.outcome(id), "approved");
    EXPECT_FALSE(approves(f.store, kRevoked)) << "revoked on disk, still trusted in memory";
    EXPECT_FALSE(on_disk(f, kRevoked));
    EXPECT_TRUE(approves(f.store, test::kWired));
    EXPECT_TRUE(on_disk(f, test::kWired));
}

// The other order: the forget's own write comes last, with an older document.
TEST(SlowApproval, IsNotOverwrittenByAnOlderForget) {
    Fixture f;
    const auto phone = f.store.approve(trust::TransportIdentity{kRevoked});
    ASSERT_TRUE(phone.has_value());
    const auto id = f.request(test::kWired);
    const auto forget = f.store.prepare_forget(phone.value());
    ASSERT_TRUE(forget.has_value());
    {
        faults::ScopedStall disk;
        ASSERT_EQ(f.confirm(id), ErrorCode::trust_approval_pending);
    }
    f.settle();
    const auto written = trust::ApprovedPhoneStore::write_prepared(forget.value());
    ASSERT_FALSE(written.has_value());
    EXPECT_EQ(written.error().code(), ErrorCode::cancelled);
    EXPECT_FALSE(f.store.apply_forget(forget.value(), written).has_value());
    EXPECT_TRUE(on_disk(f, test::kWired));
}

TEST(SlowApproval, OutlivesTheRegistrationWithoutOpeningAnythingForTheNextOne) {
    Fixture f;
    const auto id = f.request(test::kWired);
    faults::ScopedStall disk;
    ASSERT_EQ(f.confirm(id), ErrorCode::trust_approval_pending);
    ASSERT_TRUE(f.service->unregister_consumer(f.caller).has_value());
    ASSERT_TRUE(f.service->register_consumer(f.caller, f.name).has_value());
    EXPECT_TRUE(f.completed().empty()) << "reported before the write had ended";
    disk.release();
    f.settle();
    EXPECT_EQ(f.completed(), std::vector<std::string>{"approved"});
    EXPECT_EQ(f.events.count_opened(), 0U);
    EXPECT_FALSE(f.service->pairing_window_open());
    EXPECT_TRUE(on_disk(f, test::kWired));
}

TEST(SlowApproval, IsFinishedByACleanShutdown) {
    Fixture f;
    const auto id = f.request(test::kWired);
    faults::ScopedStall disk;
    ASSERT_EQ(f.confirm(id), ErrorCode::trust_approval_pending);
    disk.release_after(100ms);
    f.service.reset();
    f.policy.reset();
    EXPECT_TRUE(on_disk(f, test::kWired));
}

// The receiver stops during the write, so nobody is left to hear that it is not
// durable. The worker withdraws a Bluetooth approval all the same, so the next
// start has nothing to offer the helper. A USB approval keeps its landed record.
TEST(SlowApproval, IsWithdrawnWhenNotDurableAlsoAfterTheServiceIsGone) {
    for (const bool wireless : {true, false}) {
        Fixture f;
        const trust::TransportIdentity phone = wireless ? trust::TransportIdentity{test::kWireless}
                                                        : trust::TransportIdentity{test::kWired};
        const auto id = f.request(phone);
        const faults::ScopedFault armed{faults::Fault::dir_fsync_eio_once};
        faults::ScopedStall disk;
        ASSERT_EQ(f.confirm(id), ErrorCode::trust_approval_pending);
        disk.release_after(100ms);
        f.service.reset();
        f.policy.reset();
        EXPECT_EQ(approves(f.store, phone), !wireless);
        EXPECT_EQ(on_disk(f, phone), !wireless);
    }
}

// Giving up at the stop limit: the owner leaves at once, the held write goes on
// alone, and the file it leaves is complete.
TEST(SlowApproval, CanBeAbandonedWithoutWaitingForTheDisk) {
    Fixture f;
    ASSERT_TRUE(f.store.approve(trust::TransportIdentity{kKept}).has_value());
    const auto id = f.request(test::kWired);
    {
        faults::ScopedStall disk;
        ASSERT_EQ(f.confirm(id), ErrorCode::trust_approval_pending);
        const auto start = std::chrono::steady_clock::now();
        f.service->abandon_approval();
        f.service->refresh_consumer_owner();
        EXPECT_EQ(f.outcome(id), "pending") << "a result nobody knows";
        EXPECT_EQ(f.store.forget_phone(aa::core::PhoneId{1}).error().code(), ErrorCode::ipc_queue_full);
        f.service.reset();
        f.policy.reset();
        EXPECT_LT(std::chrono::steady_clock::now() - start, 1s);
    }
    for (int turn = 0; !on_disk(f, test::kWired) && turn < 1000; ++turn) std::this_thread::sleep_for(5ms);
    EXPECT_TRUE(on_disk(f, test::kWired));
    EXPECT_TRUE(on_disk(f, kKept));
}

// A run killed between the rename and the directory sync leaves a record that
// may not be durable. The next start offers the helper nothing until it is.
TEST(SlowApproval, LoadedApprovalsAreOfferedToTheHelperOnlyOnceDurable) {
    Fixture f;
    ASSERT_TRUE(f.store.approve(trust::TransportIdentity{test::kWireless}).has_value());
    trust::ApprovedPhoneStore restarted{f.dir.file()};
    ASSERT_TRUE(restarted.load().has_value());
    const trust::PairingPolicy policy{restarted, f.clock};
    {
        const faults::ScopedFault armed{faults::Fault::dir_fsync};
        EXPECT_FALSE(restarted.confirm_loaded().has_value());
        EXPECT_FALSE(policy.approved_wireless().has_value());
        EXPECT_FALSE(restarted.approve(trust::TransportIdentity{kKept}).has_value());
        EXPECT_FALSE(policy.approved_wireless().has_value());
    }
    EXPECT_TRUE(restarted.confirm_loaded().has_value());
    ASSERT_TRUE(policy.approved_wireless().has_value());
    EXPECT_EQ(policy.approved_wireless()->size(), 1U);
}

// SIGKILL while the disk hangs, before each of the three disk steps of the
// write. The next start loads a complete file: the revoked phone stays revoked,
// the kept one stays approved, and the new one is there only after the rename.
TEST(SlowApproval, KilledReceiverLeavesACompleteFileAndNoRevokedPhone) {
    for (const int step : {1, 2, 3}) {
        Fixture f;
        const auto revoked = f.store.approve(trust::TransportIdentity{kRevoked});
        ASSERT_TRUE(revoked.has_value());
        ASSERT_TRUE(f.store.approve(trust::TransportIdentity{kKept}).has_value());
        ASSERT_TRUE(f.store.forget_phone(revoked.value()).has_value());
        const auto id = f.request(test::kWired);

        const pid_t child = ::fork();
        ASSERT_GE(child, 0);
        if (child == 0) {
            faults::set_observer([step, calls = 0]() mutable {
                if (++calls == step) for (;;) ::pause();
            });
            const auto confirmed = f.service->confirm_phone_pairing(f.caller, id);
            const bool pending = !confirmed && confirmed.error().code() == ErrorCode::trust_approval_pending &&
                                 f.service->pairing_outcome(f.caller, id).value() == "pending";
            if (pending) ::raise(SIGKILL);
            ::_exit(1);
        }
        int status = 0;
        ASSERT_EQ(::waitpid(child, &status, 0), child);
        ASSERT_TRUE(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL) << "step " << step << " status " << status;

        EXPECT_FALSE(on_disk(f, kRevoked)) << step;
        EXPECT_TRUE(on_disk(f, kKept)) << step;
        EXPECT_EQ(on_disk(f, test::kWired), step == 3) << step;
        // And the store still takes the approval after the restart.
        trust::ApprovedPhoneStore restarted{f.dir.file()};
        ASSERT_TRUE(restarted.load().has_value());
        ASSERT_TRUE(restarted.approve(trust::TransportIdentity{test::kWired}).has_value());
        EXPECT_TRUE(on_disk(f, test::kWired)) << step;
        EXPECT_FALSE(on_disk(f, kRevoked)) << step;
    }
}

} // namespace
