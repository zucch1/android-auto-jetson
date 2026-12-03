// SPDX-License-Identifier: GPL-3.0-or-later
#include "GpuFakes.hpp"

#include <aa/consumer/gpu/QualifiedOpen.hpp>

#include <gtest/gtest.h>

namespace aa::consumer::gpu {
namespace {

using namespace std::chrono_literals;

constexpr std::uint64_t kSize = 3317760; // test_pool's allocation size
constexpr std::uint64_t kKnownAu = 0xffff'0000'0000'0001ULL;
const Clock::time_point kOpened{Clock::duration{1'000'000}};

HeldAu idr() {
    HeldAu au;
    au.frame = 1;
    au.random_access = true;
    au.self_configuring = true;
    au.coded_width = 1920;
    au.coded_height = 1088;
    au.bytes = 400'000;
    return au;
}

PoolCheck checked_pool() {
    auto entry = test::test_entry();
    entry.progress_reserve = 0;
    entry.status = EntryStatus::approved;
    auto check = check_pool(*derive_layout(entry, 1920, 1088), test::test_pool(8));
    EXPECT_FALSE(check.refusal);
    return check;
}

PoolIdentities identities_of(const PoolCheck& check) {
    PoolIdentities identities;
    for (const auto& buffer : check.buffers) {
        identities[buffer.index] = BufferIdentity{buffer.inode, buffer.allocation_size};
    }
    return identities;
}

Refusal unqualified(const char* cause) { return Refusal{GpuRefusal::layout_unqualified, cause}; }

// Drives steps 0-2 up to a drained known frame.
void to_drained(QualifiedOpen& open, const PoolCheck& check) {
    ASSERT_FALSE(open.hold(idr()));
    ASSERT_FALSE(open.known_idr_submitted(kKnownAu));
    ASSERT_FALSE(open.source_change());
    ASSERT_FALSE(open.pool_allocated(check));
    ASSERT_FALSE(open.stop_issued(2));
    ASSERT_FALSE(open.output_returned());
    ASSERT_FALSE(open.capture_dequeued(CaptureEvent{0, {5000, kSize}, 3133440, false, false, kKnownAu}));
    ASSERT_FALSE(open.capture_dequeued(CaptureEvent{1, {5001, kSize}, 0, true, false, std::nullopt}));
    ASSERT_FALSE(open.output_returned());
    ASSERT_FALSE(open.finish_drain());
}

void to_armed(QualifiedOpen& open, const PoolCheck& check) {
    to_drained(open, check);
    ASSERT_FALSE(open.known_frame_checked(true));
    ASSERT_FALSE(open.known_frame_retired());
    ASSERT_FALSE(open.restarted(false, identities_of(check)));
    ASSERT_FALSE(open.submit_held(true, kOpened + 400ms));
}

TEST(QualifiedOpen, FullSequenceArmsAndPublishesOnlyRealOutput) {
    const auto check = checked_pool();
    QualifiedOpen open{21, kOpened};
    to_armed(open, check);
    EXPECT_EQ(open.step(), OpenStep::armed);
    EXPECT_EQ(open.known_frame_inode(), 5000U);
    EXPECT_TRUE(open.may_publish(CaptureEvent{0, {5000, kSize}, 3133440, false, false, 1}));
    // The known IDR's identity is reserved; it never publishes.
    EXPECT_FALSE(open.may_publish(CaptureEvent{0, {5000, kSize}, 3133440, false, false, kKnownAu}));
    // Unmatched, errored, empty or unrecorded output never publishes.
    EXPECT_FALSE(open.may_publish(CaptureEvent{0, {5000, kSize}, 3133440, false, false, std::nullopt}));
    EXPECT_FALSE(open.may_publish(CaptureEvent{0, {5000, kSize}, 3133440, false, true, 2}));
    EXPECT_FALSE(open.may_publish(CaptureEvent{0, {5000, kSize}, 0, false, false, 2}));
    EXPECT_FALSE(open.may_publish(CaptureEvent{0, {9999, kSize}, 3133440, false, false, 2}));
    EXPECT_FALSE(open.tick(kOpened + 10s)); // the deadline ends at step 5
}

TEST(QualifiedOpen, OnlyRandomAccessSelfConfiguringAusAreHeld) {
    QualifiedOpen open{21, kOpened};
    auto au = idr();
    au.self_configuring = false;
    EXPECT_EQ(open.hold(au), unqualified("not_entry_point"));
    EXPECT_EQ(open.step(), OpenStep::waiting_for_entry);
    EXPECT_FALSE(open.refusal());
    au = idr();
    au.random_access = false;
    EXPECT_EQ(open.hold(au), unqualified("not_entry_point"));
    EXPECT_FALSE(open.hold(idr()));
    EXPECT_EQ(open.held()->frame, 1U);
}

TEST(QualifiedOpen, OutOfOrderStepsRefuse) {
    QualifiedOpen open{21, kOpened};
    EXPECT_EQ(open.stop_issued(1), unqualified("sequence_violation"));
    EXPECT_EQ(open.step(), OpenStep::refused);
    EXPECT_FALSE(open.may_publish(CaptureEvent{0, {5000, kSize}, 1, false, false, 1}));
}

TEST(QualifiedOpen, PoolBeforeSourceChangeRefuses) {
    QualifiedOpen open{21, kOpened};
    ASSERT_FALSE(open.hold(idr()));
    ASSERT_FALSE(open.known_idr_submitted(kKnownAu));
    EXPECT_EQ(open.pool_allocated(checked_pool()), unqualified("sequence_violation"));
}

TEST(QualifiedOpen, OnlyTheKnownIdrsSourceChangeIsAllowed) {
    QualifiedOpen open{21, kOpened};
    ASSERT_FALSE(open.hold(idr()));
    ASSERT_FALSE(open.known_idr_submitted(kKnownAu));
    ASSERT_FALSE(open.source_change());
    EXPECT_EQ(open.source_change(), unqualified("source_change_after_known_idr"));
}

TEST(QualifiedOpen, SourceChangeInjectedAfterStepTwoRefusesBeforePublication) {
    const auto check = checked_pool();
    QualifiedOpen open{21, kOpened};
    to_drained(open, check);
    ASSERT_FALSE(open.known_frame_checked(true));
    EXPECT_EQ(open.source_change(), unqualified("source_change_after_known_idr"));
    EXPECT_FALSE(open.may_publish(CaptureEvent{0, {5000, kSize}, 3133440, false, false, 1}));
    EXPECT_EQ(open.known_frame_retired(), unqualified("source_change_after_known_idr"));
}

TEST(QualifiedOpen, HeldAuChangingThePoolIsPoolReplaced) {
    const auto check = checked_pool();
    QualifiedOpen open{21, kOpened};
    to_armed(open, check);
    EXPECT_EQ(open.source_change(), unqualified("pool_replaced"));
    EXPECT_FALSE(open.may_publish(CaptureEvent{0, {5000, kSize}, 3133440, false, false, 1}));
}

TEST(QualifiedOpen, SourceChangeAfterPublicationRefusesTheHandle) {
    const auto check = checked_pool();
    QualifiedOpen open{21, kOpened};
    to_armed(open, check);
    ASSERT_TRUE(open.may_publish(CaptureEvent{0, {5000, kSize}, 3133440, false, false, 1}));
    EXPECT_EQ(open.source_change(), unqualified("source_change_after_known_idr"));
}

TEST(QualifiedOpen, FailedPoolCheckPropagates) {
    QualifiedOpen open{21, kOpened};
    ASSERT_FALSE(open.hold(idr()));
    ASSERT_FALSE(open.known_idr_submitted(kKnownAu));
    ASSERT_FALSE(open.source_change());
    PoolCheck failed;
    failed.refusal = unqualified("pool_check:plane1_offset");
    EXPECT_EQ(open.pool_allocated(failed), unqualified("pool_check:plane1_offset"));
    EXPECT_EQ(open.step(), OpenStep::refused);
}

TEST(QualifiedOpen, DrainRules) {
    const auto check = checked_pool();
    const auto start = [&check](QualifiedOpen& open) {
        ASSERT_FALSE(open.hold(idr()));
        ASSERT_FALSE(open.known_idr_submitted(kKnownAu));
        ASSERT_FALSE(open.source_change());
        ASSERT_FALSE(open.pool_allocated(check));
        ASSERT_FALSE(open.stop_issued(1));
    };
    {
        QualifiedOpen open{21, kOpened};
        start(open);
        EXPECT_EQ(open.capture_dequeued(CaptureEvent{0, {42, kSize}, 10, false, false, kKnownAu}),
                  unqualified("unrecorded_buffer"));
    }
    {
        QualifiedOpen open{21, kOpened};
        start(open);
        EXPECT_EQ(open.capture_dequeued(CaptureEvent{0, {5000, kSize}, 10, false, true, kKnownAu}),
                  unqualified("known_frame_decode_error"));
    }
    {
        QualifiedOpen open{21, kOpened};
        start(open);
        ASSERT_FALSE(open.capture_dequeued(CaptureEvent{0, {5000, kSize}, 10, false, false, kKnownAu}));
        EXPECT_EQ(open.capture_dequeued(CaptureEvent{1, {5001, kSize}, 10, false, false, std::nullopt}),
                  unqualified("unexpected_picture"));
    }
    {
        QualifiedOpen open{21, kOpened};
        start(open);
        ASSERT_FALSE(open.capture_dequeued(CaptureEvent{0, {5000, kSize}, 0, true, false, std::nullopt}));
        ASSERT_FALSE(open.output_returned());
        EXPECT_EQ(open.finish_drain(), unqualified("known_frame_missing"));
    }
    {
        // LAST alone is not a complete drain: every pre-STOP OUTPUT buffer
        // must be back too.
        QualifiedOpen open{21, kOpened};
        start(open);
        ASSERT_FALSE(open.capture_dequeued(CaptureEvent{0, {5000, kSize}, 10, true, false, kKnownAu}));
        EXPECT_EQ(open.finish_drain(), unqualified("sequence_violation"));
    }
    {
        QualifiedOpen open{21, kOpened};
        start(open);
        ASSERT_FALSE(open.output_returned());
        EXPECT_EQ(open.output_returned(), unqualified("sequence_violation"));
    }
}

TEST(QualifiedOpen, PixelMismatchRefuses) {
    const auto check = checked_pool();
    QualifiedOpen open{21, kOpened};
    to_drained(open, check);
    EXPECT_EQ(open.known_frame_checked(false), unqualified("known_frame_mismatch"));
}

TEST(QualifiedOpen, RestartMustKeepThePool) {
    const auto check = checked_pool();
    for (int variant = 0; variant < 2; ++variant) {
        QualifiedOpen open{21, kOpened};
        to_drained(open, check);
        ASSERT_FALSE(open.known_frame_checked(true));
        ASSERT_FALSE(open.known_frame_retired());
        if (variant == 0) {
            EXPECT_EQ(open.restarted(true, identities_of(check)), unqualified("pool_reallocated"));
        } else {
            auto changed = identities_of(check);
            changed.erase(changed.begin());
            changed[0] = BufferIdentity{1, 3317760};
            EXPECT_EQ(open.restarted(false, changed), unqualified("pool_identity_changed"));
        }
    }
}

// Review P2-3: swapping two indexed allocations keeps the inode set but not
// the per-index identity.
TEST(QualifiedOpen, IdentityIsCheckedPerIndex) {
    const auto check = checked_pool();
    {
        QualifiedOpen open{21, kOpened};
        to_drained(open, check);
        ASSERT_FALSE(open.known_frame_checked(true));
        ASSERT_FALSE(open.known_frame_retired());
        auto swapped = identities_of(check);
        std::swap(swapped[0], swapped[1]);
        EXPECT_EQ(open.restarted(false, swapped), unqualified("pool_identity_changed"));
    }
    {
        QualifiedOpen open{21, kOpened};
        to_armed(open, check);
        EXPECT_FALSE(open.may_publish(CaptureEvent{0, {5001, kSize}, 3133440, false, false, 1})); // index 1's inode
        EXPECT_TRUE(open.may_publish(CaptureEvent{1, {5001, kSize}, 3133440, false, false, 1}));
    }
    {
        QualifiedOpen open{21, kOpened};
        ASSERT_FALSE(open.hold(idr()));
        ASSERT_FALSE(open.known_idr_submitted(kKnownAu));
        ASSERT_FALSE(open.source_change());
        ASSERT_FALSE(open.pool_allocated(check));
        ASSERT_FALSE(open.stop_issued(1));
        EXPECT_EQ(open.capture_dequeued(CaptureEvent{2, {5000, kSize}, 10, false, false, kKnownAu}),
                  unqualified("unrecorded_buffer"));
    }
    {
        // Same inode at the same index but another size is another allocation.
        QualifiedOpen open{21, kOpened};
        to_drained(open, check);
        ASSERT_FALSE(open.known_frame_checked(true));
        ASSERT_FALSE(open.known_frame_retired());
        auto resized = identities_of(check);
        resized[3].size += 4096;
        EXPECT_EQ(open.restarted(false, resized), unqualified("pool_identity_changed"));
    }
}

// Bot P2: the same index and inode with another size is another allocation,
// on every dequeue: during the drain and at publication.
TEST(QualifiedOpen, DequeueChecksTheWholeIdentity) {
    const auto check = checked_pool();
    {
        QualifiedOpen open{21, kOpened};
        to_armed(open, check);
        EXPECT_TRUE(open.may_publish(CaptureEvent{2, {5002, kSize}, 3133440, false, false, 1}));
        EXPECT_FALSE(open.may_publish(CaptureEvent{2, {5002, kSize + 4096}, 3133440, false, false, 1}));
    }
    {
        QualifiedOpen open{21, kOpened};
        ASSERT_FALSE(open.hold(idr()));
        ASSERT_FALSE(open.known_idr_submitted(kKnownAu));
        ASSERT_FALSE(open.source_change());
        ASSERT_FALSE(open.pool_allocated(check));
        ASSERT_FALSE(open.stop_issued(1));
        EXPECT_EQ(open.capture_dequeued(CaptureEvent{0, {5000, kSize - 4096}, 10, false, false, kKnownAu}),
                  unqualified("unrecorded_buffer"));
    }
}

// Review P2-4: approval is required at the production open boundary.
TEST(QualifiedOpen, ProductionRefusesAProvisionalPool) {
    auto check = checked_pool();
    check.status = EntryStatus::provisional;
    const auto open_to_pool = [](QualifiedOpen& open) {
        EXPECT_FALSE(open.hold(idr()));
        EXPECT_FALSE(open.known_idr_submitted(kKnownAu));
        EXPECT_FALSE(open.source_change());
    };
    QualifiedOpen production{21, kOpened};
    open_to_pool(production);
    EXPECT_EQ(production.pool_allocated(check), unqualified("entry_not_approved"));
    QualifiedOpen harness{22, kOpened, std::chrono::milliseconds{1000}, OpenAdmission::qualification_harness};
    open_to_pool(harness);
    EXPECT_FALSE(harness.pool_allocated(check));
}

TEST(QualifiedOpen, HeldAuMustReplaceTheKnownHeaders) {
    const auto check = checked_pool();
    QualifiedOpen open{21, kOpened};
    to_drained(open, check);
    ASSERT_FALSE(open.known_frame_checked(true));
    ASSERT_FALSE(open.known_frame_retired());
    ASSERT_FALSE(open.restarted(false, identities_of(check)));
    EXPECT_EQ(open.submit_held(false, kOpened + 100ms), unqualified("header_transition"));
}

TEST(QualifiedOpen, OneSecondDeadlineToStepFive) {
    const auto check = checked_pool();
    {
        QualifiedOpen open{21, kOpened};
        ASSERT_FALSE(open.hold(idr()));
        EXPECT_FALSE(open.tick(kOpened + 999ms));
        EXPECT_EQ(open.tick(kOpened + 1000ms), unqualified("validation_timeout"));
        EXPECT_EQ(open.known_idr_submitted(kKnownAu), unqualified("validation_timeout"));
    }
    {
        QualifiedOpen open{21, kOpened};
        to_drained(open, check);
        ASSERT_FALSE(open.known_frame_checked(true));
        ASSERT_FALSE(open.known_frame_retired());
        ASSERT_FALSE(open.restarted(false, identities_of(check)));
        EXPECT_EQ(open.submit_held(true, kOpened + 1s), unqualified("validation_timeout"));
    }
}

TEST(QualifiedOpen, ANewHandleInheritsNothing) {
    const auto check = checked_pool();
    QualifiedOpen first{21, kOpened};
    to_armed(first, check);
    QualifiedOpen second{22, kOpened + 2s};
    EXPECT_EQ(second.step(), OpenStep::waiting_for_entry);
    EXPECT_FALSE(second.may_publish(CaptureEvent{0, {5000, kSize}, 3133440, false, false, 1}));
    EXPECT_EQ(second.capture_generation(), 22U);
}

} // namespace
} // namespace aa::consumer::gpu
