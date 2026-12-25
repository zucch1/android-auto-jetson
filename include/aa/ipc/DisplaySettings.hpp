// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/config/ContentMargins.hpp>
#include <aa/config/Screen.hpp>
#include <aa/ipc/Control.hpp>
#include <aa/ipc/StateFile.hpp>

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>

namespace aa::ipc {

using DisplayFields = std::map<std::string, std::string>;

// The consumer's screen description (#221 phase 4, #86): the fields of the
// one panel the receiver advertises to the phone at each session start. Each
// field the consumer sets replaces the operator's --screen-* value (or the
// built-in default); a field it leaves out keeps the operator value. Values
// are validated with the operator rules (invalid_screen_field) and the
// content margin pane floor (invalid_offered_screen) for every offer the
// receiver can send, together with any stored SetContentMargins request.
//
// Keys, all decimal strings unless noted:
//   density                      120|160|240|320|480|640|automatic
//   real_density                 40..1000 (dpi)
//   pixel_aspect_ratio_e4        5000..20000 (10000 = square pixels)
//   width_margin, height_margin  stream pixels
//   content_insets.{top,bottom,left,right}         all four or none
//   stable_content_insets.{top,bottom,left,right}  all four or none
//   width, height                the stream size the pixel keys are given in;
//                                required with, and only with, a pixel key.
// Nonzero stream margins and non-square pixels need the operator's
// --screen-experimental-geometry, as on the command line.
//
// Owned by the packaged supervisor's control loop. Applies at the next phone
// session: the running session keeps the description it advertised.
class DisplaySettings final {
public:
    // `defaults` is the operator's screen in `margins.supported().front()`
    // pixels and has been validated against every offer.
    DisplaySettings(std::filesystem::path file, config::Screen defaults, bool experimental_geometry,
                    config::ContentMargins& margins);

    // Reads the saved request. A malformed file is refused (config_invalid)
    // and ignored. A well-formed request the current flags no longer allow is
    // kept but not applied, and status() reports it as not_applicable.
    [[nodiscard]] core::Result<void> load();
    // Replaces the whole consumer request; an empty map returns every field to
    // the operator value. invalid_argument leaves everything unchanged.
    // trust_store_not_durable: saved and applied, but the directory sync failed.
    // On a stalled disk it succeeds before the save ends (StateFileWriter).
    [[nodiscard]] core::Result<void> set(const DisplayFields& request, std::optional<Viewport> viewport);
    [[nodiscard]] DisplayFields status(std::optional<Viewport> viewport);
    // Called as a phone session's offer is prepared: refreshes the baseline the
    // session advertises (density=automatic follows the reported viewport).
    void begin_phone(std::optional<Viewport> viewport);
    [[nodiscard]] bool experimental_geometry() const noexcept { return experimental_geometry_; }

    // Where the saved request stands on disk (StateFileWriter).
    [[nodiscard]] StateFileWriter& writer() noexcept { return writer_; }
    // The baseline the next session starts from, for tests and logging.
    [[nodiscard]] config::Screen planned(std::optional<Viewport> viewport) const;

    // Nearest Android density bucket to `dpi`, ties to the lower bucket.
    [[nodiscard]] static std::uint32_t automatic_density(std::uint32_t dpi) noexcept;

    struct Request {
        std::optional<std::uint32_t> density;  // a bucket
        bool automatic_density{};
        std::optional<std::uint32_t> real_density, pixel_aspect_ratio_e4, width_margin, height_margin;
        std::optional<config::ScreenInsets> content_insets, stable_content_insets;
        std::optional<config::ScreenExtent> extent;
        friend bool operator==(const Request&, const Request&) = default;
    };
    // Syntax and per-key ranges only; geometry is checked by set().
    [[nodiscard]] static core::Result<Request> parse(const DisplayFields&);
    [[nodiscard]] static DisplayFields canonical(const Request&);

private:
    [[nodiscard]] config::Screen compose(const Request&, std::optional<Viewport>) const;
    [[nodiscard]] bool allowed(const Request&) const;

    StateFileWriter writer_;
    config::Screen defaults_;
    bool experimental_geometry_;
    config::ContentMargins& margins_;
    Request request_{};
    // The saved request is applied (false: none saved, or not_applicable).
    bool active_{};
    bool saved_{};
};

} // namespace aa::ipc
