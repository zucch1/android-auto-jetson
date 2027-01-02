// SPDX-License-Identifier: GPL-3.0-or-later
#include <aa/ipc/AudioChannel.hpp>
#include <fstream>
#include <gtest/gtest.h>
#include <sstream>
#include <string>

namespace aa::ipc::audio {
namespace {
const std::array<Byte, 8192> silence{};
constexpr U64 origin = 5'000'000'000'000;
constexpr Attach attach{8192, 1, 11, 12, 13};
Block begin(U64 seq = 1, U64 id = 7, Byte role = 1) {
    return {start, role, 1, 0, seq, id, id == 7 ? 31 : id, 0, 4, origin, 123456789};
}
Block data(U64 seq = 2, U64 id = 7, Byte role = 1, U32 frames = 2048) {
    auto b = begin(seq, id, role);
    b.kind = pcm;
    b.frames = frames;
    b.flags = 3;
    b.span = static_cast<U32>(frames * 1000 * ms / rate(role));
    b.samples = Bytes(silence).first(frames * (role == 1 ? 4U : 2U));
    return b;
}
Block finish(U64 seq = 3, U64 id = 7, Byte role = 1, U64 frames = 2048) {
    Block b{end, role, 0, 0, seq, id, 0, frames};
    b.reason = 1;
    return b;
}
Schedule plan() {
    return {1,
            1,
            1,
            3,
            2,
            4,
            origin + 60 * ms,
            origin + 160 * ms,
            0,
            0,
            20 * ms,
            {{{origin, origin + 42666666, origin + 120 * ms, origin + 120 * ms + 42666666}}}};
}
Position pos() { return {1, 3, 1, 2, 7, 2048, 2048, 0, 2, origin, origin + 100 * ms, 0}; }
TEST(Wire, PublishedVectors) {
    std::ifstream doc("docs/audio-handoff.md");
    std::string line;
    while (std::getline(doc, line) && !line.starts_with("### 3.4")) {
    }
    for (const Record &r : {Record(data()), Record(plan())}) {
        while (std::getline(doc, line) && line != "```text") {
        }
        ASSERT_TRUE(doc.good());
        std::vector<Byte> bytes;
        while (std::getline(doc, line) && line != "```") {
            std::istringstream in(line);
            unsigned n;
            while (in >> std::hex >> n)
                bytes.push_back(static_cast<Byte>(n));
        }
        if (std::holds_alternative<Block>(r)) {
            ASSERT_EQ(bytes.size(), 80U);
            bytes.resize(8272);
        }
        EXPECT_EQ(bytes, encode(r, 8192));
        auto decoded = decode(bytes, 8192);
        ASSERT_TRUE(decoded);
        EXPECT_EQ(encode(*decoded, 8192), bytes);
    }
}
void corrupt(const Record &r, std::initializer_list<std::pair<size_t, Byte>> fields) {
    auto bytes = encode(r, 8192);
    ASSERT_FALSE(bytes.empty());
    ASSERT_TRUE(decode(bytes, 8192));
    for (size_t n = 0; n < bytes.size(); ++n)
        ASSERT_FALSE(decode(Bytes(bytes).first(n), 8192)) << n;
    for (auto [index, value] : fields) {
        auto bad = bytes;
        bad.at(index) = value;
        EXPECT_FALSE(decode(bad, 8192)) << index;
    }
    bytes.push_back(0);
    EXPECT_FALSE(decode(bytes, 8192));
}
TEST(Wire, Malformed) {
    corrupt(attach, {{0, 2},
                     {1, 0},
                     {2, 1},
                     {3, 1},
                     {4, 1},
                     {8, 2},
                     {16, 0},
                     {24, 0},
                     {32, 0},
                     {40, 1},
                     {47, 1}});
    corrupt(
        begin(),
        {{2, 0}, {3, 3}, {12, 1}, {16, 0}, {24, 0}, {32, 0}, {40, 1}, {48, 0}, {72, 1}, {76, 1}});
    corrupt(data(), {{0, 4},
                     {1, 0},
                     {2, 4},
                     {3, 4},
                     {3, 2},
                     {4, 1},
                     {8, 1},
                     {10, 8},
                     {13, 0},
                     {16, 0},
                     {24, 0},
                     {32, 0},
                     {48, 0},
                     {72, 1}});
    corrupt(finish(),
            {{3, 1}, {12, 1}, {32, 1}, {48, 1}, {56, 1}, {64, 1}, {72, 0}, {72, 6}, {76, 1}});
    corrupt(pos(), {{2, 4},
                    {3, 4},
                    {4, 0},
                    {8, 0},
                    {16, 0},
                    {25, 0},
                    {33, 0},
                    {40, 1},
                    {63, 1},
                    {71, 1},
                    {72, 1}});
    corrupt(plan(), {{2, 0},
                     {3, 9},
                     {4, 0},
                     {8, 0},
                     {24, 0},
                     {39, 1},
                     {47, 1},
                     {48, 1},
                     {52, 2},
                     {71, 1},
                     {79, 1},
                     {87, 1},
                     {95, 1}});
    auto s = plan();
    s.count = 0;
    s.epoch = 0;
    s.reason = 1;
    corrupt(s, {{24, 1}, {48, 0}, {48, 7}, {52, 1}});
    for (U32 size : {0U, 1023U, 1025U, 8196U})
        EXPECT_FALSE(decode(encode(begin(), 8192), size));
    EXPECT_FALSE(decode(encode(data(), 8192), 1024));
    auto b = data();
    b.content = UINT64_MAX;
    EXPECT_TRUE(encode(b, 8192).empty());
    b = data();
    b.first = UINT64_MAX;
    EXPECT_TRUE(encode(b, 8192).empty());
    b = data();
    b.span = 0;
    EXPECT_TRUE(encode(b, 8192).empty());
    b = begin();
    b.phone_us = 0;
    EXPECT_TRUE(encode(b, 8192).empty());
    auto p = pos();
    p.flags = 0;
    EXPECT_TRUE(encode(p, 8192).empty());
    p = pos();
    p.received = p.presented = UINT64_MAX;
    p.unknown = 1;
    EXPECT_TRUE(encode(p, 8192).empty());
    p = pos();
    p.at = p.until;
    EXPECT_TRUE(encode(p, 8192).empty());
    s = plan();
    s.count = 2;
    s.segments[1] = s.segments[0];
    EXPECT_TRUE(encode(s, 8192).empty());
    s = plan();
    for (U64 length : {89U, 90U, 110U, 111U}) {
        s.segments[0] = {0, 100, 0, length};
        EXPECT_EQ(!encode(s, 8192).empty(), length >= 90 && length <= 110);
    }
    s.segments[0] = {0, 5000 * ms + 1, 0, 5000 * ms + 1};
    EXPECT_TRUE(encode(s, 8192).empty());
}
TEST(Wire, TransactionalOrdering) {
    Input in;
    EXPECT_FALSE(in.accept(data(), 8192));
    ASSERT_TRUE(in.accept(begin(), 8192));
    EXPECT_FALSE(in.accept(begin(2, 8), 8192));
    EXPECT_FALSE(in.accept(finish(2), 8192));
    auto first = data();
    first.flags = 1;
    for (auto change : {&Block::sequence, &Block::stream, &Block::delivery, &Block::first,
                        &Block::epoch, &Block::content, &Block::phone_us}) {
        auto bad = first;
        ++(bad.*change);
        EXPECT_FALSE(in.accept(bad, 8192));
    }
    ASSERT_TRUE(in.accept(first, 8192));
    auto next = data(3);
    next.first = 2048;
    next.content += first.span;
    next.flags = 1;
    ASSERT_TRUE(in.accept(next, 8192));
    auto bad = data(4);
    bad.first = 4096;
    bad.content += 2 * first.span;
    EXPECT_FALSE(in.accept(bad, 8192));
    auto last = finish(4, 7, 1, 4096);
    EXPECT_FALSE(in.accept(last, 8192));
    last.reason = 2;
    ASSERT_TRUE(in.accept(last, 8192));
    EXPECT_FALSE(in.accept(begin(5), 8192));
    auto b = begin(5, 8);
    EXPECT_FALSE(in.accept(b, 8192));
    b.delivery = 32;
    EXPECT_FALSE(in.accept(b, 8192));
    b.content += 2 * first.span;
    EXPECT_TRUE(in.accept(b, 8192));
}
void check(const Ledger &l, Byte role, U64 expected) {
    const auto &r = l.budget(role);
    auto c = r.totals;
    ASSERT_EQ(c.submitted, c.presented + c.output_lost + c.unreported + c.aa_cancel +
                               c.output_cancel + expected);
    ASSERT_EQ(c.held(), expected);
    ASSERT_LE(r.records, record_limit);
    ASSERT_LE(r.active, stream_limit);
}
TEST(Credits, EveryBoundary) {
    for (Byte role : {Byte(1), Byte(2), Byte(3)})
        for (U32 w : {1U, 4U})
            for (U32 frames : {1U, largest(role)}) {
                Ledger l(4000, w);
                const auto cap = 4 * rate(role);
                const U32 cost = role == 1 ? 19 : 7;
                U32 count = 0, owed = 0;
                while (owed < w) {
                    ASSERT_TRUE(l.submit(role, 1, frames, count + 1));
                    ++count;
                    check(l, role, count * frames);
                    ASSERT_LE(count * frames, cap);
                    const U32 used = count * (frames == 1 ? 1 : cost) + 2;
                    ASSERT_EQ(l.budget(role).records, used);
                    EXPECT_EQ(l.pressure(role),
                              4 * count * frames >= 3 * (cap - w * largest(role)) ||
                                  4 * used >= 3 * (record_limit - w * (cost + 2)));
                    bool room = count * frames + w * largest(role) <= cap &&
                                used + w * (cost + 2) <= record_limit;
                    ASSERT_EQ(l.credit(role, count + 1), room);
                    if (!room)
                        ++owed;
                }
                EXPECT_TRUE(l.pressure(role));
                EXPECT_TRUE(l.budget(role).withheld);
                EXPECT_FALSE(l.submit(role, 1, frames, 0));
                check(l, role, count * frames);
                l.retire();
                for (U32 n = 0; n < w; ++n)
                    ASSERT_TRUE(l.credit(role, count + 10));
                EXPECT_FALSE(l.credit(role, count + 10));
                l.close();
                check(l, role, 0);
                EXPECT_EQ(l.budget(role).totals.aa_cancel, count * frames);
            }
}
TEST(Credits, EarlyPressureAtMinimumVoiceCapacity) {
    Ledger l(2000, 4);
    for (U32 i = 1; i <= 9; ++i) {
        ASSERT_TRUE(l.submit(2, 1, 1600, i));
        check(l, 2, 1600 * i);
        EXPECT_EQ(l.pressure(2), i == 9);
        ASSERT_TRUE(l.credit(2, i));
    }
}
TEST(Credits, ExactFrameThreshold) {
    for (Byte role : {Byte(1), Byte(2), Byte(3)})
        for (U32 window : {1U, 4U}) {
            Ledger l(2000, window);
            const auto threshold = 2 * rate(role) - window * largest(role);
            U32 held = 0;
            while (held < threshold - 1) {
                auto n = std::min(largest(role), threshold - 1 - held);
                ASSERT_TRUE(l.submit(role, 1, n, 0));
                held += n;
                check(l, role, held);
                ASSERT_TRUE(l.credit(role, 0));
            }
            ASSERT_TRUE(l.submit(role, 1, 1, 0));
            check(l, role, threshold);
            ASSERT_TRUE(l.credit(role, 0));
            ASSERT_TRUE(l.submit(role, 1, 1, 0));
            check(l, role, threshold + 1);
            ASSERT_FALSE(l.credit(role, 0));
            l.retire();
            ASSERT_TRUE(l.credit(role, 10 * ms));
            ASSERT_EQ(l.budget(role).withheld_ns, 10 * ms);
            l.close();
            check(l, role, 0);
        }
}
TEST(Credits, PartialPositionReleasesFrameAndRecordBudgets) {
    Ledger l(2000, 1);
    for (U32 i = 0; i < 20; i++) {
        ASSERT_TRUE(l.submit(1, 7, 4800, i));
        EXPECT_EQ(l.credit(1, i), i < 19);
        check(l, 1, (i + 1) * 4800);
    }
    ASSERT_TRUE(l.sent(begin(), 8192));
    U64 offset = 0;
    for (U32 n : {2048U, 2048U, 704U}) {
        auto b = data(2 + offset / 2048, 7, 1, n);
        b.content += offset * 1000 * ms / 48000;
        b.first = offset;
        b.span = static_cast<U32>((offset + n) * 1000 * ms / 48000 - offset * 1000 * ms / 48000);
        b.flags = n == 704 ? 3 : 1;
        ASSERT_TRUE(l.sent(b, 8192));
        offset += n;
        check(l, 1, 96000);
    }
    Position p{1, 0, 0, 2, 7, 4800, 4799};
    ASSERT_TRUE(l.report(p));
    check(l, 1, 91201);
    EXPECT_FALSE(l.credit(1, 20));
    EXPECT_EQ(l.budget(1).records, 364U);
    ++p.presented;
    ASSERT_TRUE(l.report(p));
    check(l, 1, 91200);
    ASSERT_TRUE(l.credit(1, 21));
    EXPECT_EQ(l.budget(1).records, 363U);
}
TEST(Ledger, PromptsAndStreamLimit) {
    Ledger l(4000, 4);
    U64 seq = 0, settled = 0;
    for (U64 id = 1; id <= 10000; ++id) {
        ASSERT_TRUE(l.submit(2, id, 1, id));
        check(l, 2, id - settled);
        ASSERT_TRUE(l.credit(2, id));
        auto b = begin(seq + 1, id, 2);
        b.delivery = id;
        b.content += id * 62500;
        if (id > 64) {
            EXPECT_FALSE(l.can_start(2));
            ASSERT_FALSE(l.sent(b, 8192));
            check(l, 2, 65);
            ASSERT_TRUE(l.report({2, 2, 0, id, ++settled, 1, 1}));
            check(l, 2, 64);
        }
        ASSERT_TRUE(l.can_start(2));
        ASSERT_TRUE(l.sent(b, 8192));
        ++seq;
        check(l, 2, id - settled);
        auto x = data(++seq, id, 2, 1);
        x.delivery = id;
        x.content = b.content;
        ASSERT_TRUE(l.sent(x, 8192));
        check(l, 2, id - settled);
        ASSERT_TRUE(l.sent(finish(++seq, id, 2, 1), 8192));
        check(l, 2, id - settled);
    }
    while (settled < 10000) {
        ASSERT_TRUE(l.report({2, 2, 0, 1, ++settled, 1, 1}));
        check(l, 2, 10000 - settled);
    }
    EXPECT_EQ(l.budget(2).records, 0U);
    EXPECT_EQ(l.recent().size(), 32U);
    EXPECT_EQ(l.recent().front().id, 9969U);
    EXPECT_EQ(l.budget(2).totals.presented, 10000U);
}
TEST(Ledger, ReverseFenceAndAccounting) {
    Ledger l(4000, 1);
    Reports r(attach);
    ASSERT_TRUE(l.submit(1, 7, 2048, 1));
    check(l, 1, 2048);
    ASSERT_TRUE(l.sent(begin(), 8192));
    ASSERT_TRUE(l.sent(data(), 8192));
    EXPECT_FALSE(r.accept(pos(), l));
    auto a = attach;
    ++a.session;
    EXPECT_FALSE(r.accept(a, l));
    ASSERT_TRUE(r.accept(attach, l));
    EXPECT_FALSE(r.accept(attach, l));
    EXPECT_FALSE(r.accept(pos(), l));
    check(l, 1, 2048);
    auto p = pos();
    p.flags = 0;
    p.at = p.until = 0;
    p.presented = 100;
    p.unknown = 12;
    ASSERT_TRUE(r.accept(p, l));
    check(l, 1, 1936);
    auto s = plan();
    --s.generation;
    EXPECT_FALSE(r.accept(s, l));
    s = plan();
    ++s.epoch;
    EXPECT_FALSE(r.accept(s, l));
    ASSERT_TRUE(r.accept(plan(), l));
    ++p.sequence;
    ++p.sequence;
    for (auto field : {&Position::received, &Position::unknown, &Position::presented,
                       &Position::stream, &Position::sequence}) {
        auto bad = p;
        --(bad.*field);
        EXPECT_FALSE(r.accept(bad, l));
        check(l, 1, 1936);
    }
    p.cancelled = 1;
    EXPECT_FALSE(r.accept(p, l));
    p.cancelled = 0;
    p.presented = 200;
    p.unknown = 20;
    p.generation = 1;
    ASSERT_TRUE(r.accept(p, l));
    check(l, 1, 1828);
    EXPECT_EQ(r.generation(), 2U);
    l.retire();
    auto b = finish();
    b.reason = 2;
    ASSERT_TRUE(l.sent(b, 8192));
    ++p.sequence;
    p.cancelled = 1828;
    p.flags = 2;
    ASSERT_TRUE(r.accept(p, l));
    check(l, 1, 0);
    ++p.sequence;
    EXPECT_FALSE(r.accept(p, l));
    check(l, 1, 0);
    auto &stream = l.recent().back();
    ASSERT_EQ(stream.losses.size(), 2U);
    EXPECT_EQ(stream.losses[0].first, 100U);
    EXPECT_EQ(stream.losses[1].first, 212U);
    EXPECT_EQ(stream.counts.output_cancel, 1828U);
}
TEST(Ledger, DeathDuringSend) {
    Ledger l(4000, 4);
    ASSERT_TRUE(l.submit(1, 7, 4096, 1));
    check(l, 1, 4096);
    ASSERT_TRUE(l.sent(begin(), 8192));
    auto b = data();
    b.flags = 1;
    ASSERT_TRUE(l.sent(b, 8192));
    check(l, 1, 4096);
    ASSERT_TRUE(l.report({1, 0, 0, 2, 7, 2000, 1000}));
    check(l, 1, 3096);
    l.close(7, 3000);
    check(l, 1, 0);
    EXPECT_EQ(l.budget(1).totals.unreported, 2000U);
    EXPECT_EQ(l.budget(1).totals.aa_cancel, 1096U);
}
TEST(Content, RecordedArrivalsWithSyntheticPhoneStamps) {
    for (auto name : {"r1", "r4", "r6"}) {
        std::ifstream in(std::string("tests/fixtures/audio/") + name + ".txt");
        U64 arrival = origin, delta = 0, n = 0, next = 0;
        Clock c, missing;
        while (in >> delta) {
            arrival += delta;
            auto t = c.stamp(1, 1 + n * 2048 * 1000000 / 48000, arrival, 2048);
            ASSERT_TRUE(t);
            ASSERT_EQ(t->epoch, 1U);
            ASSERT_EQ(t->reason, 0U);
            if (n) {
                ASSERT_EQ(t->content, next);
            }
            next = t->content + t->span;
            // The same arrivals with delivery 100 missing. A 19 ms early
            // stamp on the following delivery masks the gap at that point.
            if (n < 100 || n == 101) {
                auto m = missing.stamp(1, 1 + n * 2048 * 1000000 / 48000 - (n == 101 ? 19000 : 0),
                                       arrival, 2048);
                ASSERT_TRUE(m);
                ASSERT_EQ(m->epoch, 1U);
                ASSERT_EQ(m->reason, 0U);
            }
            ++n;
        }
        ASSERT_GT(n, 42000U);
    }
}
TEST(Content, FourHours) {
    for (int ppm : {-100, 100}) {
        Clock c;
        U64 next = 0;
        for (U64 i = 0; i < 337500; ++i) {
            const auto us = 1000000 + i * 2048 * static_cast<U64>(1000000 + ppm) / 48000;
            const auto jittered = i % 2 ? us + 19000 : us - 19000;
            const auto arrival = origin + i * 2048 * 1000 * ms / 48000;
            auto picture = c.stamp(0, us, arrival);
            auto t = c.stamp(1, jittered, arrival, 2048);
            ASSERT_TRUE(picture && t);
            ASSERT_EQ(t->epoch, 1U);
            ASSERT_EQ(t->reason, 0U);
            ASSERT_LE(std::max(t->content, picture->content) -
                          std::min(t->content, picture->content),
                      20 * ms);
            if (i) {
                ASSERT_EQ(t->content, next);
            }
            for (U32 j = 0; j < 2048; j += 256) {
                const auto a = t->boundary(j, 2048), b = t->boundary(j + 256, 2048);
                ASSERT_LT(a, b);
                if (i || j) {
                    ASSERT_EQ(next, a);
                }
                next = b;
            }
            ASSERT_EQ(next, t->content + t->span);
        }
    }
}
TEST(Content, JumpsLateAnchorAndUnstamped) {
    Clock c;
    ASSERT_EQ(c.stamp(1, 0, origin, 4800)->epoch, 0U);
    auto first = c.stamp(1, 1000000, origin, 4800);
    ASSERT_EQ(first->reason, 4U);
    ASSERT_EQ(first->content, origin);
    EXPECT_EQ(c.stamp(1, 0, origin, 4800)->content, origin + 100 * ms);
    auto gap = c.stamp(1, 1240001, origin, 4800);
    EXPECT_EQ(gap->reason, 5U);
    EXPECT_EQ(gap->gap, 40 * ms + 1000);
    c.stop(1);
    EXPECT_EQ(c.stamp(1, 1300000, origin, 4800)->content, gap->content + gap->span);
    ASSERT_TRUE(c.stamp(0, 1350000, origin));
    auto jumpback = c.stamp(1, 100000, origin + 1000 * ms, 4800);
    EXPECT_TRUE(jumpback->reset);
    EXPECT_EQ(jumpback->epoch, 2U);
    EXPECT_EQ(c.stamp(0, 1400000, origin + 1010 * ms)->epoch, 0U);
    auto fixed = c.stamp(1, 500000, origin + 1020 * ms, 4800);
    EXPECT_TRUE(fixed->reset);
    EXPECT_EQ(fixed->epoch, 3U);
    EXPECT_EQ(c.stamp(0, 510000, origin + 1030 * ms)->epoch, 3U);
    EXPECT_TRUE(c.stamp(0, 10000, origin + 1040 * ms)->reset);
    EXPECT_FALSE(c.stamp(1, UINT64_MAX, origin, 1));
    EXPECT_FALSE(c.stamp(4, 1, 1, 1));
}
TEST(Ledger, FinalRequiresEndOrWriteEof) {
    Ledger l(4000, 1);
    ASSERT_TRUE(l.submit(1, 7, 2048, 1));
    ASSERT_TRUE(l.sent(begin(), 8192));
    ASSERT_TRUE(l.sent(data(), 8192));
    l.retire();
    EXPECT_FALSE(l.report(pos()));
    check(l, 1, 2048);
    l.shutdown_write();
    ASSERT_TRUE(l.report(pos()));
    check(l, 1, 0);
    ASSERT_TRUE(l.credit(1, 2));
    l.close();
    ASSERT_TRUE(l.next_session());
    EXPECT_FALSE(l.submit(1, 7, 2048, 3));
    ASSERT_TRUE(l.submit(1, 8, 2048, 3));
    ASSERT_TRUE(l.sent(begin(1, 8), 8192));
    check(l, 1, 2048);
    l.close();
    check(l, 1, 0);
}
TEST(Content, ExactJumpBoundaryAndJoin) {
    Clock c;
    ASSERT_TRUE(c.stamp(1, 1000000, origin, 4800));
    EXPECT_EQ(c.stamp(1, 1140000, origin + 100 * ms, 4800)->reason, 0U);
    EXPECT_FALSE(c.stamp(1, 1160500, origin + 200 * ms, 4800)->reset);
    ASSERT_TRUE(c.stamp(1, 100000, origin + 300 * ms, 4800)->reset);
    auto late = c.stamp(2, 1300000, origin + 310 * ms, 160);
    ASSERT_TRUE(late);
    EXPECT_EQ(late->epoch, 0U);
    auto joined = c.stamp(2, 130000, origin + 330 * ms, 160);
    ASSERT_TRUE(joined);
    EXPECT_EQ(joined->reason, 4U);
    EXPECT_EQ(joined->epoch, 2U);
}
TEST(Content, OneMissingDeliveryCanHide) {
    Clock c;
    ASSERT_TRUE(c.stamp(1, 1019000, origin, 2048));
    // Skip the stamp at +42.667 ms. Opposite jitter masks the jump.
    auto hidden = c.stamp(1, 1000000 + 85333 - 19000, origin + 85 * ms, 2048);
    ASSERT_TRUE(hidden);
    EXPECT_EQ(hidden->reason, 0U);
    EXPECT_EQ(hidden->gap, 0U);
}
} // namespace
} // namespace aa::ipc::audio
