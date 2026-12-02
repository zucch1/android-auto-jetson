// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace aa::display {

// #85 PR 7 (docs/gpu-video.md §12): what the presenter did with each frame.
//
// The receiver's content-time release (#256) is the only jitter hold. The
// presenter holds nothing: it keeps one pending frame (a one-slot mailbox), a
// newer frame replaces an undrawn one, and each pass draws the newest. This
// class does not change that; it records it.
//
// It records observed facts only. Lateness and supersession causes need the
// frame's scheduled slot, which the receiver computed and logs itself
// (`video_release`, keyed by the same wire timestamp); the join and the
// judgement are done afterwards by tools/perf/aa_video_pacing.py. Nothing here
// infers a schedule.
//
// Every offered frame ends in exactly one disposition: presented (the
// display's video_presented), superseded (replaced before any pass drew it) or
// stream_end (the stream ended or a new one began while it was pending).
// Timestamps are carried as the unsigned values the frame had; no arithmetic is
// done on them.
//
// Qt-free; owns no frames; not thread-safe: one thread, or serialised by the
// owner. A GPU presenter calls the same entry points as the raster one:
// offer() when a frame enters its mailbox, pass() after each pass that drew,
// end_stream()/begin_stream() at stream boundaries.
class PresentationPacing final {
public:
    enum class Disposition : std::uint8_t { superseded, stream_end };

    // A frame that was offered and never drawn.
    struct Lost final {
        std::uint64_t frame{};
        std::uint64_t timestamp_ns{};        // the frame's wire timestamp, unchanged
        std::uint64_t generation{};          // display stream generation
        std::int64_t offered_ns{};           // entered the mailbox (steady clock)
        std::int64_t lost_ns{};              // replaced or discarded
        std::optional<std::uint64_t> by_frame{};
        std::optional<std::uint64_t> by_timestamp_ns{};
        std::int64_t owed_since_ns{};        // oldest frame offered since the last pass
        std::optional<std::int64_t> last_pass_ns{}; // in this generation
        std::optional<std::int64_t> refresh_ns{};   // the presenter's period, when known
        Disposition disposition{};
    };

    struct Stats final {
        std::uint64_t offered{};
        std::uint64_t presented{};
        std::uint64_t superseded{};
        std::uint64_t stream_end{};
    };

    // The presenter's pass period (the screen's refresh), or nullopt when it
    // is not known. Unknown is never replaced by an older value.
    void set_refresh_ns(std::optional<std::int64_t> refresh_ns) noexcept;

    // A decoded frame enters the mailbox at now_ns. Returns the undrawn frame
    // it replaced, if any.
    std::optional<Lost> offer(std::uint64_t frame, std::uint64_t timestamp_ns, std::int64_t now_ns);

    // A pass that drew the pending frame completed at now_ns. Returns false
    // when there was no new frame (a redraw).
    bool pass(std::int64_t now_ns);

    // The stream ended: a pending frame gets its terminal disposition.
    std::optional<Lost> end_stream(std::int64_t now_ns);

    // A new stream (decoder session) starts; ends the current one first.
    std::optional<Lost> begin_stream(std::uint64_t generation, std::int64_t now_ns);

    [[nodiscard]] const Stats& stats() const noexcept { return stats_; }
    [[nodiscard]] std::uint64_t generation() const noexcept { return generation_; }
    [[nodiscard]] std::optional<std::int64_t> refresh_ns() const noexcept { return refresh_ns_; }

    // At most once per interval_ns, and only when frames were offered since
    // the last one: a `video_pacing` line with cumulative counts.
    // records_dropped is the owner's count of pacing records it could not
    // write.
    std::optional<std::string> take_summary(std::int64_t now_ns, std::uint64_t records_dropped,
                                            std::int64_t interval_ns = 1'000'000'000);

    static std::string_view disposition_name(Disposition disposition) noexcept;
    // `video_superseded` or `video_stream_discarded`, one line.
    static std::string lost_json(const Lost& record);

private:
    struct Pending final {
        std::uint64_t frame{};
        std::uint64_t timestamp_ns{};
        std::int64_t offered_ns{};
    };

    Lost lose(const Pending& old, std::int64_t now_ns, Disposition disposition);

    std::optional<Pending> pending_{};
    std::int64_t owed_since_ns_{};
    std::optional<std::int64_t> last_pass_ns_{};
    std::optional<std::int64_t> refresh_ns_{};
    std::uint64_t generation_{};
    Stats stats_{};
    std::optional<std::int64_t> last_summary_ns_{};
    std::uint64_t offered_at_summary_{};
};

} // namespace aa::display
