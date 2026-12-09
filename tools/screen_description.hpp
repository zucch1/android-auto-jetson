// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// The receiver's "screen_description" log line: the screen description a
// receiver advertises to the phone (#86, #221). Shared by the wired receiver
// and the packaged supervisor.

#include <aa/config/Screen.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace aa::tools {

// Numeric installer settings contain no phone identifiers or credentials.
inline void append_screen_insets(std::string& line, std::string_view name,
                          const std::optional<aa::config::ScreenInsets>& value) {
    line.append(",\"").append(name).append("\":");
    if (!value) { line += "null"; return; }
    line += "{\"top\":" + std::to_string(value->top)
        + ",\"bottom\":" + std::to_string(value->bottom)
        + ",\"left\":" + std::to_string(value->left)
        + ",\"right\":" + std::to_string(value->right) + "}";
}

inline std::string screen_description_event(const aa::config::Screen &screen) {
    std::string screen_event = "{\"event\":\"screen_description\",\"density\":" + std::to_string(screen.density);
    const auto add_screen_field = [&](const char* name, const std::optional<std::uint32_t>& value) {
        screen_event += ",\"" + std::string{name} + "\":" + (value ? std::to_string(*value) : "null");
    };
    add_screen_field("real_density", screen.real_density);
    add_screen_field("pixel_aspect_ratio_e4", screen.pixel_aspect_ratio_e4);
    add_screen_field("decoder_additional_depth", screen.decoder_additional_depth);
    add_screen_field("width_margin", screen.width_margin);
    add_screen_field("height_margin", screen.height_margin);
    add_screen_field("theme", screen.theme);
    append_screen_insets(screen_event, "margins", screen.margins);
    append_screen_insets(screen_event, "content_insets", screen.content_insets);
    append_screen_insets(screen_event, "stable_content_insets", screen.stable_content_insets);
    return screen_event + "}";
}

} // namespace aa::tools
