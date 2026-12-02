// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/display/PresentationPacing.hpp>

#include <array>
#include <cstddef>
#include <cstdint>

namespace aa::display {

// #282 (docs/gpu-video.md §12): PresentationPacing for the gpu_upload presenter.
//
// The CPU presenter decides a frame's fate on the GUI thread, so it calls
// PresentationPacing in that order. The upload scene decides on its render
// thread: a frame published on the GUI thread can already be drawn while its
// `queued` event is still on its way back. Offering the next frame at once
// would call the drawn one superseded. So this keeps the frames published and
// not yet settled, in publish order, and replays each into PresentationPacing
// only when its own terminal UploadEvent has arrived and every earlier frame
// has settled:
//
//   offer(frame, timestamp, its publish time)   the mailbox entry, as published
//   drawn       -> pass(drawn time)             the pass that drew it
//   superseded  -> left pending                 the next offer reports it,
//                                               with that frame as replacement
//   dropped     -> discard(at)                  hidden, dropped, failed, retired
//
// Each frame keeps the stream generation it was published under. finish()
// ends every unsettled frame as discarded (teardown, log swap). The upload
// scene settles every frame it is given exactly once, so the window never
// fills in practice; if it does, the oldest frame is ended as discarded and
// its late event is ignored, as is any event for a frame this never saw.
//
// Qt-free; one thread (the GUI thread); owns no frames; no allocation.
class UploadPacing final {
public:
    enum class Fate : std::uint8_t { drawn, superseded, dropped };
    static constexpr std::size_t kWindow{32};

    explicit UploadPacing(PresentationPacing& pacing) noexcept : pacing_(pacing) {}

    // A frame entered the upload item's mailbox (VideoItem::publish).
    template <class Push>
    void published(std::uint64_t frame, std::uint64_t timestamp_ns, std::int64_t now_ns, Push&& push) {
        if (count_ == kWindow) { end_oldest(now_ns, push); }
        flights_[(head_ + count_) % kWindow] = Flight{frame, timestamp_ns, pacing_.generation(), now_ns, false,
                                                      Fate::dropped, 0};
        ++count_;
    }

    // The scene's terminal disposition of a frame; at_ns is when it happened.
    template <class Push>
    void settled(std::uint64_t frame, std::uint64_t timestamp_ns, Fate fate, std::int64_t at_ns, Push&& push) {
        for (std::size_t i = 0; i < count_; ++i) {
            auto& flight = flights_[(head_ + i) % kWindow];
            if (!flight.settled && flight.frame == frame && flight.timestamp_ns == timestamp_ns) {
                flight.settled = true;
                flight.fate = fate;
                flight.at_ns = at_ns;
                break;
            }
        }
        while (count_ != 0 && flights_[head_].settled) {
            const auto flight = flights_[head_];
            pop();
            offer(flight, push);
            if (flight.fate == Fate::drawn) {
                if (const auto drawn = pacing_.pass(flight.at_ns)) { push(*drawn); }
            } else if (flight.fate == Fate::dropped) {
                if (const auto dropped = pacing_.discard(flight.at_ns)) { push(*dropped); }
            }
        }
    }

    // The presenter is going away or the log is replaced: nothing published
    // will be settled here any more. Each is ended as discarded, in order.
    template <class Push>
    void finish(std::int64_t now_ns, Push&& push) {
        while (count_ != 0) { end_oldest(now_ns, push); }
        if (const auto dropped = pacing_.discard(now_ns)) { push(*dropped); }
    }

    [[nodiscard]] std::size_t in_flight() const noexcept { return count_; }

private:
    struct Flight final {
        std::uint64_t frame;
        std::uint64_t timestamp_ns;
        std::uint64_t generation;
        std::int64_t offered_ns;
        bool settled;
        Fate fate;
        std::int64_t at_ns;
    };

    void pop() noexcept {
        head_ = (head_ + 1) % kWindow;
        --count_;
    }

    template <class Push>
    void offer(const Flight& flight, Push& push) {
        const auto current = pacing_.generation();
        pacing_.set_generation(flight.generation);
        const auto replaced = pacing_.offer(flight.frame, flight.timestamp_ns, flight.offered_ns);
        pacing_.set_generation(current);
        if (replaced) { push(*replaced); }
    }

    template <class Push>
    void end_oldest(std::int64_t now_ns, Push& push) {
        const auto flight = flights_[head_];
        pop();
        offer(flight, push);
        if (const auto dropped = pacing_.discard(now_ns)) { push(*dropped); }
    }

    PresentationPacing& pacing_;
    std::array<Flight, kWindow> flights_{};
    std::size_t head_{};
    std::size_t count_{};
};

} // namespace aa::display
