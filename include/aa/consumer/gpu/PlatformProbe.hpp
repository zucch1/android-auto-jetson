// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/consumer/gpu/LayoutAllowlist.hpp>

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace aa::consumer::gpu {

// "# R39 (release), REVISION: 2.2, GCID: ..." -> "R39.2.2". Nothing else is
// accepted: a line that does not parse gives no release, never a guess.
[[nodiscard]] std::optional<std::string> parse_l4t_release(std::string_view nv_tegra_release);

// Versions of `names` from a dpkg status database ("Package:", "Status:",
// "Version:" stanzas). Only installed packages ("install ok installed")
// count; a missing package is absent from the result.
[[nodiscard]] std::vector<std::pair<std::string, std::string>> parse_dpkg_versions(
    std::string_view status, const std::vector<std::string>& names);

// Packages the fingerprint records (§3 rule 3, §15 "Record the actual ...
// packages"). Absent packages are simply not recorded.
[[nodiscard]] const std::vector<std::string>& fingerprint_packages();

struct FingerprintSources final {
    std::string nv_tegra_release_path{"/etc/nv_tegra_release"};
    std::string dpkg_status_path{"/var/lib/dpkg/status"};
    // EGL facts come from the presentation library, which owns the display;
    // the consumer library includes no EGL header (§2).
    std::string egl_vendor;
    std::string egl_version;
    std::optional<std::string> kernel_release_override{}; // tests; default uname(2)
};

struct FingerprintResult final {
    std::optional<PlatformFingerprint> fingerprint{};
    std::optional<Refusal> refusal{}; // runtime_missing with the missing source as cause
};

[[nodiscard]] FingerprintResult collect_platform_fingerprint(const FingerprintSources& sources);

} // namespace aa::consumer::gpu
