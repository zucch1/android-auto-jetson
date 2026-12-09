// SPDX-License-Identifier: GPL-3.0-or-later
// The reference display's content pane: the GetContentMarginsStatus geometry
// with the session's stream margins folded in, as the widget crops it and
// maps touch relative to it (#342, #221 phase 4).
#pragma once

#include <aa/config/ContentMargins.hpp>

#include <array>
#include <charconv>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <string_view>

namespace aa::display {

// Unsigned decimal digits only, as tools::parse_uint64_strict. Repeated here
// because media_playout_options.hpp pulls in audio headers that clash with
// Qt's `slots` macro in the widget tests.
[[nodiscard]] inline bool parse_pane_number(std::string_view text, std::uint64_t& out) noexcept {
    if (text.empty()) return false;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), out);
    return error == std::errc{} && end == text.data() + text.size();
}

[[nodiscard]] inline std::optional<config::ContentMargins::Geometry> effective_margins(
    const std::map<std::string, std::string>& status) {
    std::array<std::uint32_t, 6> values{};
    const std::array keys{"width", "height", "top", "bottom", "left", "right"};
    for (std::size_t i = 0; i < keys.size(); ++i) {
        const auto entry = status.find(keys[i]);
        std::uint64_t number{};
        if (entry == status.end() || !parse_pane_number(entry->second, number) ||
            number > std::numeric_limits<std::uint32_t>::max()) return std::nullopt;
        values[i] = static_cast<std::uint32_t>(number);
    }
    // 1.7.0: stream margins of the session's display description. The phone
    // centres its content between them (lower half on the left and top), so
    // crop them like content margins and send touch relative to what is left
    // (#342). Unverified on a phone: stream margins stay operator opt-in.
    std::array<std::uint32_t, 2> stream{};
    const std::array stream_keys{"width_margin", "height_margin"};
    for (std::size_t i = 0; i < stream_keys.size(); ++i) {
        const auto entry = status.find(stream_keys[i]);
        if (entry == status.end()) continue;
        std::uint64_t number{};
        if (!parse_pane_number(entry->second, number) || number >= values[i]) return std::nullopt;
        stream[i] = static_cast<std::uint32_t>(number);
    }
    const auto width_margin = stream[0];
    const auto height_margin = stream[1];
    return config::ContentMargins::Geometry{{values[0], values[1]},
                                            {values[2] + height_margin / 2,
                                             values[3] + (height_margin - height_margin / 2),
                                             values[4] + width_margin / 2,
                                             values[5] + (width_margin - width_margin / 2)}};
}

} // namespace aa::display
