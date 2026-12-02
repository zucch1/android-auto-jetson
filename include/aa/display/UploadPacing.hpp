// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/display/PresentationPacing.hpp>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <utility>

namespace aa::display {

// #282 (docs/gpu-video.md §12): PresentationPacing outcomes for the gpu_upload
// presenter.
//
// The CPU presenter decides a frame's fate on the GUI thread, in the order it
// happens, so PresentationPacing's one-slot state machine can be driven
// directly. The upload scene decides on its render thread: a frame published
// on the GUI thread can already be drawn, replaced in the renderer or dropped
// while the GUI thread has not heard of it yet, and a stream boundary or a
// refresh change on the GUI thread can fall between a draw and its report.
//
// So the outcome of each publication is built from timestamped facts instead
// of from the order reports arrive in:
//   - every publication has its own token (UploadScene::publish), so a late
//     report can only settle the publication it is about;
//   - `superseded` carries the publication that actually replaced it and when;
//   - each pass (a drawn frame's draw time), each phase reset (stream
//     boundary, idle, refresh change, discard) and each refresh period is kept
//     with its time, and an outcome at `at_ns` reads the last pass before it,
//     unless a reset came between, and the refresh in effect at `at_ns`.
// Outcomes are written in publish order, each once its own report and every
// earlier one has arrived; their facts are read by time, not by that order.
// `owed_since_ns` at `at_ns` is the older of: the oldest offer after the last
// pass or drop before `at_ns`, and the start of the frame's own replacement
// chain (a publication inherits the debt of each one it replaced; a pass
// clears only the chain it drew), as on the CPU path.
// A drawn report carries the refresh period the render side saw (read at
// the swap); if it disagrees with the timestamped history at the draw time,
// for example because the period changed between draw and swap, the draw is
// untrusted: that outcome's refresh and phase are unknown (`null`), and it
// is a phase reset, not an anchor, for later outcomes.
// finish() writes every report already received and ends the rest as
// discarded; a full window ends only its oldest unreported publication, and
// counts it (take_evicted) so the owner can mark its log incomplete.
//
// Qt-free; one thread (the GUI thread); owns no frames; no allocation.
class UploadPacing final {
public:
    using Outcome = PresentationPacing::Outcome;
    using Kind = PresentationPacing::Kind;
    enum class Fate : std::uint8_t { drawn, superseded, dropped };

    // One report from the upload scene: a publication's terminal disposition.
    // drawn: at = draw time; superseded: at = replacement time, by_* = the
    // replacement; dropped: at = when it was dropped (hidden, failed, ...).
    struct Report final {
        std::uint64_t publication{};
        Fate fate{};
        std::int64_t at_ns{};
        std::uint64_t by_frame{};
        std::uint64_t by_timestamp_ns{};
        std::uint64_t by_publication{}; // superseded: the replacement's token
        // drawn: the period in effect for the draw as the render side saw it
        // (0: unknown); nullopt: not carried, the history decides.
        std::optional<std::int64_t> refresh_ns{};
    };

    static constexpr std::size_t kWindow{64};
    static constexpr std::size_t kHistory{64};
    static constexpr std::size_t kOffers{256};

    // Frames published from now on belong to this stream generation.
    void set_generation(std::uint64_t generation) noexcept { generation_ = generation; }
    // The presenter's pass period from now_ns, or nullopt when unknown. A
    // change (to unknown too) is a phase reset, as on the CPU path.
    void set_refresh_ns(std::optional<std::int64_t> refresh_ns, std::int64_t now_ns) noexcept {
        const std::int64_t next = refresh_ns && *refresh_ns > 0 ? *refresh_ns : 0;
        if (refresh_count_ != 0 && refresh_[refresh_count_ - 1].value == next) { return; }
        if (refresh_count_ == 0 && next == 0) { return; }
        insert(refresh_, refresh_count_, Fact{now_ns, next});
        insert(phase_, phase_count_, Fact{now_ns, 0});
    }
    // Stream boundary or idle: the presenter's phase is unknown from now_ns.
    void forget_phase(std::int64_t now_ns) noexcept { insert(phase_, phase_count_, Fact{now_ns, 0}); }

    // A frame entered the upload item's mailbox at now_ns under `publication`.
    template <class Push>
    void published(std::uint64_t publication, std::uint64_t frame, std::uint64_t timestamp_ns, std::int64_t now_ns,
                   Push&& push) {
        if (publication == 0) { return; }
        if (count_ == kWindow) {
            ++evicted_;
            end_oldest(now_ns, push);
        }
        flights_[(head_ + count_) % kWindow] =
            Flight{publication, frame, timestamp_ns, generation_, now_ns, now_ns, std::nullopt};
        ++count_;
        offers_[(offers_head_ + offers_count_) % kOffers] = now_ns;
        if (offers_count_ == kOffers) {
            offers_head_ = (offers_head_ + 1) % kOffers;
        } else {
            ++offers_count_;
        }
    }

    // The scene's report for one publication. A report for a publication this
    // never saw, or already ended, is ignored.
    template <class Push>
    void reported(const Report& report, Push&& push) {
        for (std::size_t i = 0; i < count_; ++i) {
            auto& flight = flights_[(head_ + i) % kWindow];
            if (flight.publication == report.publication && !flight.report) {
                flight.report = report;
                if (report.fate == Fate::drawn) {
                    // An untrusted draw resets the phase instead of anchoring it.
                    const bool trusted = !untrusted(report);
                    insert(phase_, phase_count_, Fact{report.at_ns, trusted ? report.at_ns : 0});
                }
                if (report.fate == Fate::dropped) { insert(phase_, phase_count_, Fact{report.at_ns, 0}); }
                if (report.fate != Fate::superseded) { insert(clears_, clears_count_, Fact{report.at_ns, 0}); }
                if (report.fate == Fate::superseded) { inherit(report.by_publication, flight.chain_since_ns, i + 1); }
                break;
            }
        }
        drain(push);
    }

    // Nothing more will be reported here (teardown, log swap, destruction):
    // reports already received are written as they are, the rest as discarded.
    template <class Push>
    void finish(std::int64_t now_ns, Push&& push) {
        while (count_ != 0) {
            if (flights_[head_].report) {
                drain(push);
            } else {
                end_oldest(now_ns, push);
            }
        }
    }

    [[nodiscard]] std::size_t in_flight() const noexcept { return count_; }
    // Publications a full window ended unresolved since the last call.
    [[nodiscard]] std::uint64_t take_evicted() noexcept { return std::exchange(evicted_, 0); }

private:
    struct Flight final {
        std::uint64_t publication;
        std::uint64_t frame;
        std::uint64_t timestamp_ns;
        std::uint64_t generation;
        std::int64_t offered_ns;
        std::int64_t chain_since_ns; // oldest offer in its replacement chain
        std::optional<Report> report;
    };

    // The replacement inherits the replaced publication's debt.
    void inherit(std::uint64_t by_publication, std::int64_t since_ns, std::size_t from) noexcept {
        for (std::size_t i = from; i < count_; ++i) {
            auto& flight = flights_[(head_ + i) % kWindow];
            if (flight.publication == by_publication) {
                if (since_ns < flight.chain_since_ns) { flight.chain_since_ns = since_ns; }
                return;
            }
        }
    }

    // A drawn report whose carried period disagrees with the history at the
    // draw time (the history only gains facts timed after the GUI saw them,
    // so this does not change once the report has arrived).
    [[nodiscard]] bool untrusted(const Report& report) const noexcept {
        if (!report.refresh_ns) { return false; }
        std::int64_t history = 0;
        if (const auto refresh = before(refresh_, refresh_count_, report.at_ns, true)) { history = refresh->value; }
        return *report.refresh_ns <= 0 || *report.refresh_ns != history;
    }
    // A timestamped fact. Phase: value is a pass time, or 0 for a reset.
    // Refresh: value is the period from at_ns on (0: unknown).
    struct Fact final {
        std::int64_t at_ns;
        std::int64_t value;
    };
    using History = std::array<Fact, kHistory>;

    // Kept sorted by time; a full history forgets its oldest fact.
    static void insert(History& history, std::size_t& count, Fact fact) noexcept {
        if (count == kHistory) {
            for (std::size_t i = 1; i < count; ++i) { history[i - 1] = history[i]; }
            --count;
        }
        std::size_t at = count;
        while (at != 0 && history[at - 1].at_ns > fact.at_ns) {
            history[at] = history[at - 1];
            --at;
        }
        history[at] = fact;
        ++count;
    }

    // The last fact strictly before t (phase) or at or before t (refresh).
    static std::optional<Fact> before(const History& history, std::size_t count, std::int64_t t,
                                      bool inclusive) noexcept {
        for (std::size_t i = count; i != 0; --i) {
            const auto& fact = history[i - 1];
            if (fact.at_ns < t || (inclusive && fact.at_ns == t)) { return fact; }
        }
        return std::nullopt;
    }

    // The older of the oldest offer after the last pass or drop strictly
    // before at_ns, and the start of this frame's replacement chain.
    [[nodiscard]] std::int64_t owed_since(const Flight& flight, std::int64_t at_ns) const noexcept {
        const auto cleared = before(clears_, clears_count_, at_ns, false);
        std::int64_t owed = flight.chain_since_ns;
        for (std::size_t i = 0; i < offers_count_; ++i) {
            const auto offered = offers_[(offers_head_ + i) % kOffers];
            if (offered > at_ns) { break; }
            if (!cleared || offered > cleared->at_ns) {
                if (offered < owed) { owed = offered; }
                break; // offers are in time order: the first one is the oldest
            }
        }
        return owed;
    }

    Outcome outcome(const Flight& flight, Kind kind, std::int64_t at_ns, bool untrusted_draw = false) const noexcept {
        Outcome out{kind, flight.frame, flight.timestamp_ns, flight.generation, flight.offered_ns, at_ns,
                    0, 0, owed_since(flight, at_ns), 0, 0};
        if (const auto pass = before(phase_, phase_count_, at_ns, false)) { out.last_pass_ns = pass->value; }
        if (const auto refresh = before(refresh_, refresh_count_, at_ns, true)) { out.refresh_ns = refresh->value; }
        if (untrusted_draw) {
            // The render side saw another period than the history holds at
            // this time: neither the rate nor the phase is established.
            out.refresh_ns = 0;
            out.last_pass_ns = 0;
        }
        return out;
    }

    void pop() noexcept {
        head_ = (head_ + 1) % kWindow;
        --count_;
    }

    template <class Push>
    void drain(Push& push) {
        while (count_ != 0 && flights_[head_].report) {
            const auto flight = flights_[head_];
            const auto& report = *flight.report;
            pop();
            // A report never precedes its own publication on one clock; a
            // clamp keeps the record well-formed if a clock read disagrees.
            const auto at = report.at_ns < flight.offered_ns ? flight.offered_ns : report.at_ns;
            if (report.fate == Fate::drawn) {
                push(outcome(flight, Kind::presented, at, untrusted(report)));
            } else if (report.fate == Fate::superseded) {
                auto out = outcome(flight, Kind::superseded, at);
                out.by_frame = report.by_frame;
                out.by_timestamp_ns = report.by_timestamp_ns;
                push(out);
            } else {
                push(outcome(flight, Kind::discarded, at));
            }
        }
    }

    template <class Push>
    void end_oldest(std::int64_t now_ns, Push& push) {
        const auto flight = flights_[head_];
        pop();
        insert(phase_, phase_count_, Fact{now_ns, 0});
        insert(clears_, clears_count_, Fact{now_ns, 0});
        push(outcome(flight, Kind::discarded, now_ns));
        drain(push);
    }

    std::array<Flight, kWindow> flights_{};
    std::size_t head_{};
    std::size_t count_{};
    History phase_{};
    std::size_t phase_count_{};
    History refresh_{};
    std::size_t refresh_count_{};
    History clears_{};
    std::size_t clears_count_{};
    std::array<std::int64_t, kOffers> offers_{};
    std::size_t offers_head_{};
    std::size_t offers_count_{};
    std::uint64_t generation_{};
    std::uint64_t evicted_{};
};

// Lock-free bounded handoff of Reports from any thread (render thread, GUI
// thread, watchdog) to the one GUI-thread consumer. A producer never waits:
// on a full ring the report is dropped and counted, and its publication is
// later ended as discarded. (Vyukov bounded queue, single consumer.)
class UploadReportRing final {
public:
    static constexpr std::size_t kSize{256};

    // `start` is a test seam: positions near SIZE_MAX exercise wraparound.
    explicit UploadReportRing(std::size_t start = 0) noexcept : enqueue_(start), dequeue_(start) {
        for (std::size_t i = 0; i < kSize; ++i) {
            cells_[(start + i) % kSize].sequence.store(start + i, std::memory_order_relaxed);
        }
    }
    UploadReportRing(const UploadReportRing&) = delete;
    UploadReportRing& operator=(const UploadReportRing&) = delete;

    bool push(const UploadPacing::Report& report) noexcept {
        auto position = enqueue_.load(std::memory_order_relaxed);
        for (;;) {
            auto& cell = cells_[position % kSize];
            const auto sequence = cell.sequence.load(std::memory_order_acquire);
            // Modular distance: correct across size_t wraparound.
            const auto distance = static_cast<std::ptrdiff_t>(sequence - position);
            if (distance == 0) {
                if (enqueue_.compare_exchange_weak(position, position + 1, std::memory_order_relaxed)) {
                    cell.report = report;
                    cell.sequence.store(position + 1, std::memory_order_release);
                    return true;
                }
            } else if (distance < 0) {
                dropped_.fetch_add(1, std::memory_order_relaxed);
                return false;
            } else {
                position = enqueue_.load(std::memory_order_relaxed);
            }
        }
    }

    // Consumer only.
    std::optional<UploadPacing::Report> pop() noexcept {
        auto& cell = cells_[dequeue_ % kSize];
        if (cell.sequence.load(std::memory_order_acquire) != dequeue_ + 1) { return std::nullopt; }
        const auto report = cell.report;
        cell.sequence.store(dequeue_ + kSize, std::memory_order_release);
        ++dequeue_;
        return report;
    }

    [[nodiscard]] std::uint64_t dropped() const noexcept { return dropped_.load(std::memory_order_relaxed); }

private:
    struct Cell final {
        std::atomic<std::size_t> sequence{};
        UploadPacing::Report report{};
    };
    std::array<Cell, kSize> cells_{};
    std::atomic<std::size_t> enqueue_{};
    std::size_t dequeue_{};
    std::atomic<std::uint64_t> dropped_{};
};

} // namespace aa::display
