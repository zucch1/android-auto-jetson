// SPDX-License-Identifier: GPL-3.0-or-later
#include <aa/display/PresentationPacing.hpp>

namespace aa::display {

namespace {

std::string number_or_null(const std::optional<std::int64_t>& value) {
    return value ? std::to_string(*value) : std::string{"null"};
}

std::string number_or_null(const std::optional<std::uint64_t>& value) {
    return value ? std::to_string(*value) : std::string{"null"};
}

} // namespace

void PresentationPacing::set_refresh_ns(std::optional<std::int64_t> refresh_ns) noexcept {
    refresh_ns_ = refresh_ns && *refresh_ns > 0 ? refresh_ns : std::nullopt;
}

PresentationPacing::Lost PresentationPacing::lose(const Pending& old, std::int64_t now_ns,
                                                  Disposition disposition) {
    Lost lost{};
    lost.frame = old.frame;
    lost.timestamp_ns = old.timestamp_ns;
    lost.generation = generation_;
    lost.offered_ns = old.offered_ns;
    lost.lost_ns = now_ns;
    lost.owed_since_ns = owed_since_ns_;
    lost.last_pass_ns = last_pass_ns_;
    lost.refresh_ns = refresh_ns_;
    lost.disposition = disposition;
    if (disposition == Disposition::superseded) {
        ++stats_.superseded;
    } else {
        ++stats_.stream_end;
    }
    return lost;
}

std::optional<PresentationPacing::Lost> PresentationPacing::offer(std::uint64_t frame, std::uint64_t timestamp_ns,
                                                                 std::int64_t now_ns) {
    ++stats_.offered;
    std::optional<Lost> replaced;
    if (pending_) {
        replaced = lose(*pending_, now_ns, Disposition::superseded);
        replaced->by_frame = frame;
        replaced->by_timestamp_ns = timestamp_ns;
    } else {
        owed_since_ns_ = now_ns;
    }
    pending_ = Pending{frame, timestamp_ns, now_ns};
    return replaced;
}

bool PresentationPacing::pass(std::int64_t now_ns) {
    if (!pending_) { return false; }
    pending_.reset();
    last_pass_ns_ = now_ns;
    ++stats_.presented;
    return true;
}

std::optional<PresentationPacing::Lost> PresentationPacing::end_stream(std::int64_t now_ns) {
    std::optional<Lost> lost;
    if (pending_) { lost = lose(*pending_, now_ns, Disposition::stream_end); }
    pending_.reset();
    last_pass_ns_.reset();
    return lost;
}

std::optional<PresentationPacing::Lost> PresentationPacing::begin_stream(std::uint64_t generation,
                                                                        std::int64_t now_ns) {
    auto lost = end_stream(now_ns);
    generation_ = generation;
    return lost;
}

std::optional<std::string> PresentationPacing::take_summary(std::int64_t now_ns, std::uint64_t records_dropped,
                                                            std::int64_t interval_ns) {
    if (!last_summary_ns_) {
        if (stats_.offered == 0) { return std::nullopt; }
        last_summary_ns_ = now_ns;
        return std::nullopt;
    }
    if (now_ns - *last_summary_ns_ < interval_ns || stats_.offered == offered_at_summary_) { return std::nullopt; }
    last_summary_ns_ = now_ns;
    offered_at_summary_ = stats_.offered;
    return "{\"event\":\"video_pacing\",\"generation\":" + std::to_string(generation_) +
        ",\"refresh_ns\":" + number_or_null(refresh_ns_) +
        ",\"offered\":" + std::to_string(stats_.offered) +
        ",\"presented\":" + std::to_string(stats_.presented) +
        ",\"superseded\":" + std::to_string(stats_.superseded) +
        ",\"stream_end\":" + std::to_string(stats_.stream_end) +
        ",\"records_dropped\":" + std::to_string(records_dropped) + "}\n";
}

std::string_view PresentationPacing::disposition_name(Disposition disposition) noexcept {
    switch (disposition) {
    case Disposition::superseded: return "superseded";
    case Disposition::stream_end: return "stream_end";
    }
    return "unknown";
}

std::string PresentationPacing::lost_json(const Lost& record) {
    const char* event = record.disposition == Disposition::superseded ? "video_superseded" : "video_stream_discarded";
    return std::string{"{\"event\":\""} + event + "\",\"frame\":" + std::to_string(record.frame) +
        ",\"timestamp_ns\":" + std::to_string(record.timestamp_ns) +
        ",\"generation\":" + std::to_string(record.generation) +
        ",\"offered_ns\":" + std::to_string(record.offered_ns) +
        ",\"lost_ns\":" + std::to_string(record.lost_ns) +
        ",\"by_frame\":" + number_or_null(record.by_frame) +
        ",\"by_timestamp_ns\":" + number_or_null(record.by_timestamp_ns) +
        ",\"owed_since_ns\":" + std::to_string(record.owed_since_ns) +
        ",\"last_pass_ns\":" + number_or_null(record.last_pass_ns) +
        ",\"refresh_ns\":" + number_or_null(record.refresh_ns) + "}\n";
}

} // namespace aa::display
