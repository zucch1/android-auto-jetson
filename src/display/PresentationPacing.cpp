// SPDX-License-Identifier: GPL-3.0-or-later
#include <aa/display/PresentationPacing.hpp>

namespace aa::display {

void PresentationPacing::set_refresh_ns(std::optional<std::int64_t> refresh_ns) noexcept {
    const std::int64_t next = refresh_ns && *refresh_ns > 0 ? *refresh_ns : 0;
    // A pass at the old cadence says nothing about the new phase: unknown
    // until a pass at this one.
    if (next != refresh_ns_) { last_pass_ns_ = 0; }
    refresh_ns_ = next;
}

PresentationPacing::Outcome PresentationPacing::outcome(Kind kind, std::int64_t now_ns) const noexcept {
    return Outcome{kind, pending_->frame, pending_->timestamp_ns, pending_->generation, pending_->offered_ns,
                   now_ns, 0, 0, owed_since_ns_, last_pass_ns_, refresh_ns_};
}

std::optional<PresentationPacing::Outcome> PresentationPacing::offer(std::uint64_t frame, std::uint64_t timestamp_ns,
                                                                    std::int64_t now_ns) noexcept {
    std::optional<Outcome> replaced;
    if (pending_) {
        replaced = outcome(Kind::superseded, now_ns);
        replaced->by_frame = frame;
        replaced->by_timestamp_ns = timestamp_ns;
    } else {
        owed_since_ns_ = now_ns;
    }
    pending_ = Pending{frame, timestamp_ns, generation_, now_ns};
    return replaced;
}

std::optional<PresentationPacing::Outcome> PresentationPacing::pass(std::int64_t now_ns) noexcept {
    if (!pending_) { return std::nullopt; }
    auto drawn = outcome(Kind::presented, now_ns);
    pending_.reset();
    last_pass_ns_ = now_ns;
    return drawn;
}

std::optional<PresentationPacing::Outcome> PresentationPacing::discard(std::int64_t now_ns) noexcept {
    if (!pending_) { return std::nullopt; }
    auto dropped = outcome(Kind::discarded, now_ns);
    pending_.reset();
    last_pass_ns_ = 0; // a stream end loses the presenter's phase
    return dropped;
}

std::string PresentationPacing::json(const Outcome& o) {
    const char* kind = o.kind == Kind::presented ? "presented" : o.kind == Kind::superseded ? "superseded" : "discarded";
    std::string line = std::string{"{\"event\":\"video_outcome\",\"kind\":\""} + kind +
        "\",\"frame\":" + std::to_string(o.frame) + ",\"timestamp_ns\":" + std::to_string(o.timestamp_ns) +
        ",\"generation\":" + std::to_string(o.generation) + ",\"offered_ns\":" + std::to_string(o.offered_ns) +
        ",\"at_ns\":" + std::to_string(o.at_ns);
    if (o.kind == Kind::superseded) {
        line += ",\"by_frame\":" + std::to_string(o.by_frame) + ",\"by_timestamp_ns\":" + std::to_string(o.by_timestamp_ns);
    }
    line += ",\"owed_since_ns\":" + std::to_string(o.owed_since_ns) + ",\"last_pass_ns\":" +
        (o.last_pass_ns != 0 ? std::to_string(o.last_pass_ns) : std::string{"null"}) + ",\"refresh_ns\":" +
        (o.refresh_ns != 0 ? std::to_string(o.refresh_ns) : std::string{"null"}) + "}\n";
    return line;
}

} // namespace aa::display
