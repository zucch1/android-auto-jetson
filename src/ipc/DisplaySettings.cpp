// SPDX-License-Identifier: GPL-3.0-or-later
#include <aa/ipc/DisplaySettings.hpp>
#include <aa/ipc/LiveApply.hpp>
#include <aa/ipc/StateFile.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdlib>
#include <utility>

namespace aa::ipc {
namespace {

constexpr std::array<std::uint32_t, 6> kBuckets{120, 160, 240, 320, 480, 640};
constexpr std::array<std::string_view, 4> kSides{"top", "bottom", "left", "right"};
constexpr std::size_t kMaxFileBytes = 1024;
constexpr std::size_t kMaxKeys = 16;

std::optional<std::uint32_t> decimal(std::string_view text) {
    // Canonical unsigned decimal: no sign, no leading zero, fits 32 bits.
    if (text.empty() || text.size() > 10 || (text.size() > 1 && text.front() == '0')) return std::nullopt;
    std::uint32_t value{};
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.data() + text.size()) return std::nullopt;
    return value;
}

void put_insets(DisplayFields& out, std::string_view prefix, const std::optional<config::ScreenInsets>& insets) {
    if (!insets) return;
    const std::array<std::uint32_t, 4> values{insets->top, insets->bottom, insets->left, insets->right};
    for (std::size_t side = 0; side < kSides.size(); ++side) {
        out.emplace(std::string{prefix} + "." + std::string{kSides[side]}, std::to_string(values[side]));
    }
}

// The consumer-settable fields of a screen, with `prefix` before each key.
void put_screen(DisplayFields& out, std::string_view prefix, const config::Screen& screen) {
    const std::string p{prefix};
    out.emplace(p + "density", std::to_string(screen.density));
    const auto put = [&](const char* key, const std::optional<std::uint32_t>& value) {
        if (value) out.emplace(p + key, std::to_string(*value));
    };
    put("real_density", screen.real_density);
    put("pixel_aspect_ratio_e4", screen.pixel_aspect_ratio_e4);
    put("width_margin", screen.width_margin);
    put("height_margin", screen.height_margin);
    put_insets(out, p + "content_insets", screen.content_insets);
    put_insets(out, p + "stable_content_insets", screen.stable_content_insets);
}

} // namespace

DisplaySettings::DisplaySettings(std::filesystem::path file, config::Screen defaults, bool experimental_geometry,
                                 config::ContentMargins& margins)
    : writer_(std::move(file)), defaults_(std::move(defaults)), experimental_geometry_(experimental_geometry),
      margins_(margins) {}

std::uint32_t DisplaySettings::automatic_density(std::uint32_t dpi) noexcept {
    std::uint32_t best = kBuckets.front();
    for (const auto bucket : kBuckets) {
        const auto distance = bucket > dpi ? bucket - dpi : dpi - bucket;
        const auto current = best > dpi ? best - dpi : dpi - best;
        if (distance < current) best = bucket;
    }
    return best;
}

core::Result<DisplaySettings::Request> DisplaySettings::parse(const DisplayFields& fields) {
    if (fields.size() > kMaxKeys) return Error{ErrorCode::invalid_argument};
    Request request;
    std::optional<std::uint32_t> width, height;
    std::array<std::array<std::optional<std::uint32_t>, 4>, 2> insets{};
    for (const auto& [key, text] : fields) {
        if (key == "density" && text == "automatic") {
            request.automatic_density = true;
            continue;
        }
        const auto value = decimal(text);
        if (!value) return Error{ErrorCode::invalid_argument};
        if (key == "density") {
            if (std::find(kBuckets.begin(), kBuckets.end(), *value) == kBuckets.end()) {
                return Error{ErrorCode::invalid_argument};
            }
            request.density = *value;
        } else if (key == "real_density") {
            if (*value < 40 || *value > 1000) return Error{ErrorCode::invalid_argument};
            request.real_density = *value;
        } else if (key == "pixel_aspect_ratio_e4") {
            if (*value < 5000 || *value > 20000) return Error{ErrorCode::invalid_argument};
            request.pixel_aspect_ratio_e4 = *value;
        } else if (key == "width_margin") {
            request.width_margin = *value;
        } else if (key == "height_margin") {
            request.height_margin = *value;
        } else if (key == "width") {
            width = *value;
        } else if (key == "height") {
            height = *value;
        } else {
            bool matched = false;
            for (std::size_t group = 0; group < 2 && !matched; ++group) {
                const std::string_view prefix = group == 0 ? "content_insets." : "stable_content_insets.";
                if (!std::string_view{key}.starts_with(prefix)) continue;
                const auto side = std::string_view{key}.substr(prefix.size());
                for (std::size_t index = 0; index < kSides.size(); ++index) {
                    if (side == kSides[index]) {
                        insets[group][index] = *value;
                        matched = true;
                    }
                }
            }
            if (!matched) return Error{ErrorCode::invalid_argument};
        }
    }
    for (std::size_t group = 0; group < 2; ++group) {
        const auto& sides = insets[group];
        const bool any = sides[0] || sides[1] || sides[2] || sides[3];
        if (!any) continue;
        if (!(sides[0] && sides[1] && sides[2] && sides[3])) return Error{ErrorCode::invalid_argument};
        auto& target = group == 0 ? request.content_insets : request.stable_content_insets;
        target = config::ScreenInsets{*sides[0], *sides[1], *sides[2], *sides[3]};
    }
    const bool pixels = request.width_margin || request.height_margin || request.content_insets ||
                        request.stable_content_insets;
    if (pixels != (width.has_value() || height.has_value())) return Error{ErrorCode::invalid_argument};
    if (pixels) {
        if (!width || !height || *width == 0 || *height == 0) return Error{ErrorCode::invalid_argument};
        request.extent = config::ScreenExtent{*width, *height};
        // Bound every pixel value in the stream it is given in, before any
        // scaling: a margin or inset group that does not fit there is refused
        // here, so scaling can never wrap a huge value into a small one.
        config::Screen pixel_fields;
        pixel_fields.width_margin = request.width_margin;
        pixel_fields.height_margin = request.height_margin;
        pixel_fields.content_insets = request.content_insets;
        pixel_fields.stable_content_insets = request.stable_content_insets;
        if (!config::invalid_screen_field(pixel_fields, *width, *height).empty()) {
            return Error{ErrorCode::invalid_argument};
        }
    }
    return request;
}

DisplayFields DisplaySettings::canonical(const Request& request) {
    DisplayFields out;
    if (request.automatic_density) out.emplace("density", "automatic");
    if (request.density) out.emplace("density", std::to_string(*request.density));
    const auto put = [&](const char* key, const std::optional<std::uint32_t>& value) {
        if (value) out.emplace(key, std::to_string(*value));
    };
    put("real_density", request.real_density);
    put("pixel_aspect_ratio_e4", request.pixel_aspect_ratio_e4);
    put("width_margin", request.width_margin);
    put("height_margin", request.height_margin);
    put_insets(out, "content_insets", request.content_insets);
    put_insets(out, "stable_content_insets", request.stable_content_insets);
    if (request.extent) {
        out.emplace("width", std::to_string(request.extent->width));
        out.emplace("height", std::to_string(request.extent->height));
    }
    return out;
}

bool DisplaySettings::allowed(const Request& request) const {
    // The checked request must name a stream the receiver can offer, and the
    // fields the display does not crop or map yet need the operator opt-in.
    const auto& supported = margins_.supported();
    if (supported.empty()) return false;
    if (request.extent && std::find(supported.begin(), supported.end(), *request.extent) == supported.end()) {
        return false;
    }
    if (experimental_geometry_) return true;
    return request.width_margin.value_or(0) == 0 && request.height_margin.value_or(0) == 0 &&
           request.pixel_aspect_ratio_e4.value_or(10000) == 10000;
}

config::Screen DisplaySettings::compose(const Request& request, std::optional<Viewport> viewport) const {
    auto screen = defaults_;
    if (request.real_density) screen.real_density = request.real_density;
    if (request.pixel_aspect_ratio_e4) screen.pixel_aspect_ratio_e4 = request.pixel_aspect_ratio_e4;
    if (request.extent && !margins_.supported().empty()) {
        config::Screen pixels;
        pixels.width_margin = request.width_margin;
        pixels.height_margin = request.height_margin;
        pixels.content_insets = request.content_insets;
        pixels.stable_content_insets = request.stable_content_insets;
        pixels = config::scale_screen(pixels, *request.extent, margins_.supported().front());
        if (pixels.width_margin) screen.width_margin = pixels.width_margin;
        if (pixels.height_margin) screen.height_margin = pixels.height_margin;
        if (pixels.content_insets) screen.content_insets = pixels.content_insets;
        if (pixels.stable_content_insets) screen.stable_content_insets = pixels.stable_content_insets;
    }
    if (request.density) {
        screen.density = *request.density;
    } else if (request.automatic_density) {
        const auto dpi = screen.real_density ? *screen.real_density
                         : viewport && viewport->dpi != 0 ? viewport->dpi : 0;
        if (dpi != 0) screen.density = automatic_density(dpi);
    }
    return screen;
}

config::Screen DisplaySettings::planned(std::optional<Viewport> viewport) const {
    return active_ ? compose(request_, viewport) : defaults_;
}

core::Result<void> DisplaySettings::load() {
    const auto read = read_state_file(writer_.file(), kMaxFileBytes);
    if (!read) return read.error();
    if (!read.value()) return {};
    std::string_view text{*read.value()};
    DisplayFields fields;
    while (!text.empty()) {
        const auto end = text.find('\n');
        if (end == std::string_view::npos) return Error{ErrorCode::config_invalid};
        const auto line = text.substr(0, end);
        text.remove_prefix(end + 1);
        const auto equals = line.find('=');
        if (equals == std::string_view::npos || equals == 0 ||
            !fields.emplace(std::string{line.substr(0, equals)}, std::string{line.substr(equals + 1)}).second) {
            return Error{ErrorCode::config_invalid};
        }
    }
    const auto parsed = parse(fields);
    if (!parsed || canonical(parsed.value()) != fields) return Error{ErrorCode::config_invalid};
    request_ = parsed.value();
    saved_ = !fields.empty();
    active_ = saved_ && allowed(request_) && margins_.set_baseline(compose(request_, std::nullopt)).has_value();
    return {};
}

core::Result<void> DisplaySettings::set(const DisplayFields& fields, std::optional<Viewport> viewport) {
    const auto parsed = parse(fields);
    if (!parsed || !allowed(parsed.value())) return Error{ErrorCode::invalid_argument};
    const bool clear = fields.empty();
    const auto candidate = clear ? defaults_ : compose(parsed.value(), viewport);
    if (!margins_.check_baseline(candidate)) return Error{ErrorCode::invalid_argument};
    std::string data;
    for (const auto& [key, value] : canonical(parsed.value())) data += key + "=" + value + "\n";
    const auto written = writer_.save(std::move(data));
    if (!written && written.error().code() != ErrorCode::trust_store_not_durable) return written;
    request_ = parsed.value();
    saved_ = !clear;
    const bool applied = margins_.set_baseline(candidate).has_value();
    active_ = !clear && applied;
    return written;
}

void DisplaySettings::begin_phone(std::optional<Viewport> viewport) {
    // Only density can differ from the checked baseline (automatic follows
    // the viewport), so the geometry check here repeats the one set() made.
    // A refresh, not a new description: a refused start stays reported until
    // a start succeeds or the consumer changes something (review of #351).
    if (active_) static_cast<void>(margins_.refresh_baseline(compose(request_, viewport)));
}

DisplayFields DisplaySettings::status(std::optional<Viewport> viewport) {
    DisplayFields out;
    const auto& supported = margins_.supported();
    if (!supported.empty()) {
        out.emplace("reference.width", std::to_string(supported.front().width));
        out.emplace("reference.height", std::to_string(supported.front().height));
    }
    // `takes_effect` keeps its 1.8.0 value: without ApplySettingsNow every
    // field waits for the next phone session. 1.10.0 adds `apply_class`: how
    // ApplySettingsNow applies the description and each field.
    out.emplace("takes_effect", "next_session");
    out.emplace("apply_class", std::string{to_string(ApplyClass::reconnect)});
    for (const auto* field : {"density", "real_density", "pixel_aspect_ratio_e4", "width_margin", "height_margin",
                              "content_insets", "stable_content_insets"}) {
        out.emplace(std::string{"apply_class."} + field, std::string{to_string(display_field_apply_class(field))});
    }
    out.emplace("experimental_geometry", experimental_geometry_ ? "true" : "false");
    out.emplace("request.status", !saved_ ? "none" : active_ ? "active" : "not_applicable");
    // The last session start was refused: its screen missed the pane floor.
    if (margins_.refused()) out.emplace("reason", "offer_refused");
    out.emplace("save", std::string{to_string(writer_.state())});
    if (saved_) {
        for (const auto& [key, value] : canonical(request_)) out.emplace("requested." + key, value);
    }
    put_screen(out, "default.", defaults_);
    put_screen(out, "planned.", planned(viewport));
    if (const auto advertised = margins_.advertised()) {
        out.emplace("advertised.width", std::to_string(advertised->primary.width));
        out.emplace("advertised.height", std::to_string(advertised->primary.height));
        put_screen(out, "advertised.", advertised->screen);
    }
    return out;
}

} // namespace aa::ipc
