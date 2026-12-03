// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace aa::consumer {

enum class DecodeExecution { synchronous, worker };

[[nodiscard]] constexpr std::string_view to_string(DecodeExecution execution) noexcept {
    return execution == DecodeExecution::worker ? "worker" : "synchronous";
}

struct DecodeCompletion final {
    std::uint64_t session_ns{};
    std::uint64_t frame{};
    std::uint64_t sequence{};
    std::uint64_t timestamp_ns{};
    std::uint64_t submitted_ns{};
    std::uint64_t completed_ns{};
    // Diagnostic steady_clock ns. Arrival and successful push return are parallel branches:
    // neither is required to precede the other. Missing evidence stays null.
    std::optional<std::uint64_t> push_returned_ns{};
    std::optional<std::uint64_t> sink_pad_observed_arrival_ns{};
    std::optional<std::uint64_t> pull_returned_ns{};
    std::optional<std::uint64_t> map_copy_started_ns{};
    DecodeExecution execution{DecodeExecution::synchronous};
    std::optional<std::uint64_t> cpu_copies{};
    std::optional<std::uint64_t> cpu_copied_bytes{};
    // §8: new whenever the decoder's backing changes, also within a stream.
    // Unset where the stream has one backing: the session identity serves.
    std::optional<std::uint64_t> capture_generation{};
};

using DecodeCompletionObserver = std::function<void(const DecodeCompletion&)>;

// Canonical colour descriptions built from GStreamer enum values.
struct DecodeColourDisagreement final {
    std::string decoder_caps;
    std::string stream;
};

inline std::string decode_colour_json(const DecodeColourDisagreement& event) {
    return "{\"event\":\"video_colour\",\"source\":\"stream\",\"decoder_caps\":\"" +
        event.decoder_caps + "\",\"stream\":\"" + event.stream + "\"}";
}

inline std::string decode_completion_json(const DecodeCompletion& event) {
    const auto optional_ns = [](const std::optional<std::uint64_t>& value) {
        return value ? std::to_string(*value) : std::string{"null"};
    };
    std::string line = "{\"event\":\"video_decode_completed\",\"session_ns\":" +
        std::to_string(event.session_ns) + ",\"frame\":" + std::to_string(event.frame) +
        ",\"sequence\":" + std::to_string(event.sequence) + ",\"timestamp_ns\":" +
        std::to_string(event.timestamp_ns) + ",\"submitted_ns\":" +
        std::to_string(event.submitted_ns) + ",\"completed_ns\":" +
        std::to_string(event.completed_ns) + ",\"push_returned_ns\":" +
        optional_ns(event.push_returned_ns) + ",\"sink_pad_observed_arrival_ns\":" +
        optional_ns(event.sink_pad_observed_arrival_ns) + ",\"pull_returned_ns\":" +
        optional_ns(event.pull_returned_ns) + ",\"map_copy_started_ns\":" +
        optional_ns(event.map_copy_started_ns) + ",\"execution\":\"" +
        std::string{to_string(event.execution)} + "\"";
    if (event.cpu_copies) {
        line += ",\"cpu_copies\":" + optional_ns(event.cpu_copies) +
            ",\"cpu_copied_bytes\":" + optional_ns(event.cpu_copied_bytes) +
            ",\"gl_uploads\":0,\"stream_id\":" + std::to_string(event.session_ns) +
            ",\"capture_generation\":" + std::to_string(event.capture_generation.value_or(event.session_ns)) +
            ",\"decoded_ns\":" + std::to_string(event.completed_ns) +
            ",\"scheduled_ns\":" + std::to_string(event.timestamp_ns);
    }
    return line + "}";
}

} // namespace aa::consumer
