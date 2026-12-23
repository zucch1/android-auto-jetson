// SPDX-License-Identifier: GPL-3.0-or-later
// What the reference display contributes to `automatic` video (#186).
#pragma once

#include <aa/config/VideoProfiles.hpp>
#include <aa/ipc/Control.hpp>

#include <QSize>

#include <cstdint>

namespace aa::display {

// The viewport to report: the panel, when 1080p60 fits it, else `baseline`.
inline ipc::Viewport offer_viewport(ipc::Viewport baseline, QSize panel) {
    constexpr auto wide = config::kZeroCopyVideoProfile;
    if (panel.width() < wide.width || panel.height() < wide.height) return baseline;
    constexpr int kMax = 8192; // SetDisplayViewport's bound
    return {static_cast<std::uint16_t>(qMin(panel.width(), kMax)),
            static_cast<std::uint16_t>(qMin(panel.height(), kMax)), baseline.dpi};
}

// Software decode is qualified up to 720p30 H.264 only.
inline bool exceeds_software_baseline(const protocol::VideoProfile& caps) {
    constexpr auto top = config::kFallbackVideoProfile;
    return caps.codec != top.codec || caps.width > top.width || caps.height > top.height || caps.fps > top.fps;
}

} // namespace aa::display
