// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <cstdint>
#include <deque>
#include <map>
#include <optional>
#include <span>
#include <variant>
#include <vector>

namespace aa::ipc::audio {
using U64 = std::uint64_t;
using U32 = std::uint32_t;
using Byte = std::uint8_t;
using Bytes = std::span<const Byte>;
constexpr U64 ms = 1'000'000;
constexpr U32 rate(Byte role) { return role == 1 ? 48000 : 16000; }
constexpr U32 largest(Byte role) { return role == 1 ? 4800 : 3200; }
constexpr bool valid_role(Byte role) { return role >= 1 && role <= 3; }
constexpr bool payload_ok(U32 n) { return n >= 1024 && n <= 8192 && n % 4 == 0; }
constexpr U32 record_limit = 16384;
constexpr U32 stream_limit = 64;
constexpr U32 loss_limit = 64;

enum Kind : Byte { start = 1, pcm = 2, end = 3 };
struct Block {
    Kind kind{};
    Byte role{}, flags{};
    U32 frames{};
    U64 sequence{}, stream{}, delivery{}, first{}, epoch{}, content{}, phone_us{};
    U32 reason{}, span{};
    Bytes samples{}; // borrowed from the packet
};
struct Attach {
    U32 payload{};
    U64 sequence{1}, incarnation{}, grant{}, session{};
    bool operator==(const Attach &) const = default;
};
struct Position {
    Byte role{}, flags{};
    U32 route{};
    U64 sequence{}, stream{}, received{}, presented{}, cancelled{}, generation{}, at{}, until{},
        unknown{};
};
struct Segment {
    U64 from{}, to{}, speaker_from{}, speaker_to{};
};
struct Schedule {
    Byte role{}, count{};
    U32 route{};
    U64 sequence{}, generation{}, epoch{}, sampled{}, until{};
    U32 reason{}, more{};
    U64 delay{};
    std::array<Segment, 8> segments{};
};
using Record = std::variant<Block, Attach, Position, Schedule>;
// Empty on invalid fields. Check MSG_TRUNC before decode. Commit sequence only on send.
bool valid_record(const Record &, U32 payload);
std::vector<Byte> encode(const Record &, U32 payload);
std::optional<Record> decode(Bytes, U32 payload);

// One per endpoint. A failed check leaves the cursor unchanged.
class Input {
  public:
    bool accept(const Block &, U32 payload);

  private:
    struct Cursor {
        U64 stream{}, first{}, delivery{}, epoch{}, content{}, phone_us{};
        U32 frames{};
        bool last{};
    };
    std::array<Cursor, 4> roles_{};
    struct Floor {
        U64 epoch{}, content{}, stream{}, delivery{};
    };
    std::array<Floor, 4> floors_{};
    U64 sequence_{};
};

struct Counts {
    U64 submitted{}, presented{}, output_lost{}, unreported{}, aa_cancel{}, output_cancel{};
    U64 held() const {
        return submitted - presented - output_lost - unreported - aa_cancel - output_cancel;
    }
};
struct Range {
    U64 first{}, frames{};
};
struct Stream {
    Byte role{};
    U64 id{}, sent{}, received{}, epoch{};
    Counts counts;
    std::vector<Range> losses;
    bool started{}, ended{};
    U32 reason{};
};
struct Budget {
    Counts totals;
    U32 records{}, owed{}, active{};
    bool withheld{};
    U64 withheld_ns{};
};
// One grant. submit before returning a credit. sent only after successful send.
// An admission may wait in AA even when can_start is false.
class Ledger {
  public:
    Ledger(U32 capacity_ms, U32 window);
    bool submit(Byte role, U64 id, U32 frames, U64 now);
    bool can_start(Byte role) const;
    bool sent(const Block &, U32 payload);
    bool credit(Byte role, U64 now); // caller returns the oldest owed credit
    bool pressure(Byte role) const;
    const Budget &budget(Byte role) const;
    const Stream *find(U64 id) const;
    const auto &recent() const { return recent_; }
    const auto &open() const { return entries_; }   // unsettled streams by id
    U64 withheld_ns(Byte role, U64 now) const;      // the wait that still runs included
    // A grant comes before the transport is known and outlives it. Only while
    // nothing is unsettled or owed.
    bool set_window(U32 window);
    bool report(const Position &); // counts only, use Reports for wire input
    bool knows(Byte role, U64 epoch) const;
    void retire();         // closes admission and allows cancellation
    bool next_session();   // after settlement, keep stream ids and grant totals
    void shutdown_write(); // after shutdown(SHUT_WR), final reports may omit END
    void close(U64 intent_stream = 0, U64 intent_end = 0); // after last report, or worker death
  private:
    struct Entry : Stream {
        std::deque<U64> boundaries;
        std::deque<U64> deliveries;
    };
    struct Role : Budget {
        U64 latest{}, epoch{};
        std::optional<U64> since;
    };
    bool room(Byte role) const;
    void fold(U64 id);
    U64 capacity_, window_;
    bool retiring_{}, shutdown_{};
    U64 highest_{};
    Input input_;
    std::array<Role, 4> roles_{};
    std::map<U64, Entry> entries_;
    std::deque<Stream> recent_;
};

// Reverse direction, one per attempt. The caller discards observations from
// generations below generation(), and invalidates snapshots on an increase.
class Reports {
  public:
    explicit Reports(Attach expected) : expected_(expected) {}
    bool accept(const Record &, Ledger &);
    U64 generation() const { return generation_; }

  private:
    Attach expected_;
    U64 sequence_{}, generation_{};
    U32 route_{};
};

struct Timing {
    U64 epoch{}, content{}, gap{};
    U32 span{}, reason{}; // END before this delivery (0 for continuity)
    bool reset{};         // END 4 on all open roles
    U64 boundary(U32 offset, U32 frames) const;
};
class Clock {
  public:
    // role 0 is video (frames=0). nullopt means invalid input or arithmetic overflow.
    std::optional<Timing> stamp(Byte role, U64 phone_us, U64 arrival, U32 frames = 0);
    void stop(Byte role);

  private:
    struct Lane {
        U64 next{}, last_us{};
        bool running{}, known{}, joining{};
    };
    std::array<Lane, 4> lanes_{};
    U64 epoch_{}, anchor_us_{}, anchor_ns_{}, ref_mapped_{}, ref_arrival_{};
    std::optional<Timing> map(Byte, U64, U64, U32);
};
} // namespace aa::ipc::audio
