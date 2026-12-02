// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <optional>
#include <string>

namespace aa::display {

// #85 PR 7 (docs/gpu-video.md §12): what the presenter did with each frame.
//
// The receiver's content-time release (#256) is the only jitter hold. The
// presenter holds nothing: it keeps one pending frame (a one-slot mailbox), a
// newer frame replaces an undrawn one, and each pass draws the newest. This
// class does not change that; it records it, as observed facts only. Lateness
// and causes are judged afterwards against the receiver's own slots
// (tools/perf/aa_video_pacing.py, joined by AU id and wire timestamp).
//
// Every offered frame gets exactly one Outcome: presented (the pass that drew
// it), superseded (replaced before any pass drew it) or discarded (the
// presenter dropped it at a stream end). The owner calls the entry points
// exactly where its own mailbox does the same thing. Timestamps are carried
// unchanged; no arithmetic is done on them.
//
// Qt-free; owns no frames; not thread-safe: one thread, or serialised by the
// owner. Outcome is trivially copyable, for diagnostics::RecordFileLog.
class PresentationPacing final {
public:
    enum class Kind : std::uint8_t { presented, superseded, discarded };

    struct Outcome final {
        Kind kind;
        std::uint64_t frame;          // AU id on the video socket
        std::uint64_t timestamp_ns;   // wire timestamp, unchanged
        std::uint64_t generation;     // display stream generation at offer
        std::int64_t offered_ns;      // entered the mailbox (steady clock)
        std::int64_t at_ns;           // drawn, replaced or discarded
        std::uint64_t by_frame;       // superseded: the replacement (else 0)
        std::uint64_t by_timestamp_ns;
        std::int64_t owed_since_ns;   // oldest frame offered since the last pass
        std::int64_t last_pass_ns;    // 0: no pass yet
        std::int64_t refresh_ns;      // presenter period at at_ns; 0: unknown
    };

    // The presenter's pass period now, or nullopt when unknown. Unknown is
    // never replaced by an older value. A change (to unknown too) forgets the
    // last pass: the phase is unknown until a pass at the new period.
    void set_refresh_ns(std::optional<std::int64_t> refresh_ns) noexcept;
    // Stream teardown or idle: the presenter's phase is unknown from here.
    // The pending frame, if any, is untouched.
    void forget_phase() noexcept { last_pass_ns_ = 0; }
    // Frames offered from now on belong to this stream generation.
    void set_generation(std::uint64_t generation) noexcept { generation_ = generation; }

    // A frame enters the mailbox; returns the undrawn frame it replaced.
    std::optional<Outcome> offer(std::uint64_t frame, std::uint64_t timestamp_ns, std::int64_t now_ns) noexcept;
    // A pass drew the pending frame; nullopt when nothing new was pending.
    std::optional<Outcome> pass(std::int64_t now_ns) noexcept;
    // The presenter dropped its pending frame (stream end, or the presenter
    // itself is going away); also forgets the phase.
    std::optional<Outcome> discard(std::int64_t now_ns) noexcept;

    [[nodiscard]] std::uint64_t generation() const noexcept { return generation_; }

    static std::string json(const Outcome& outcome);

private:
    struct Pending final {
        std::uint64_t frame;
        std::uint64_t timestamp_ns;
        std::uint64_t generation;
        std::int64_t offered_ns;
    };

    Outcome outcome(Kind kind, std::int64_t now_ns) const noexcept;

    std::optional<Pending> pending_{};
    std::int64_t owed_since_ns_{};
    std::int64_t last_pass_ns_{};
    std::int64_t refresh_ns_{};
    std::uint64_t generation_{};
};

} // namespace aa::display
