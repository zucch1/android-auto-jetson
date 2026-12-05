// SPDX-License-Identifier: GPL-3.0-or-later
// An operator's allowlist file of PROVISIONAL entries, for hardware testing of
// an entry before the owner approves it. Only an explicit qualification flag
// reads it; the product's default (the shipped, owner-approved allowlist) never
// does. A file cannot grant approval: every entry it holds is provisional, and
// provisional entries open only with OpenAdmission::qualification_harness.
//
//   # aa-gpu-qualification-allowlist 1
//   [entry]
//   l4t_release = R39.2.2
//   multimedia_version = <nvidia-l4t-multimedia version>
//   codec = h264                      (h264 or h265)
//   bit_depth = 8
//   coded_width = 1920                (or a range, 1281-1920)
//   coded_height = 1088
//   modifier = 0x0300000000606014
//   pitch_alignment = 64
//   plane1_row_alignment = 128        (these three, or the two fixed_ keys
//   chroma_row_alignment = 128         for a single coded size)
//   allocation_alignment = 1
//   fixed_plane1_offset = 442368
//   fixed_allocation_size = 679936
//   allocation_size_exact = true
//   progress_reserve = 5
//   fingerprint = <PlatformFingerprint::canonical() of the platform>
//   evidence = <where the evidence is>
#pragma once

#include <aa/consumer/gpu/LayoutAllowlist.hpp>

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace aa::consumer::gpu {

struct QualificationAllowlist final {
    std::vector<LayoutEntry> entries{};
    std::string error{}; // empty when the whole file parsed
};

inline constexpr std::string_view kQualificationAllowlistHeader = "# aa-gpu-qualification-allowlist 1";

// Strict: the header line first, known keys only, each once per entry, every
// required key present, and at least one entry. Any error yields no entries.
[[nodiscard]] QualificationAllowlist parse_qualification_allowlist(std::string_view text);
[[nodiscard]] QualificationAllowlist load_qualification_allowlist(const std::string& path);

// The file text of `entries` (their status is not written).
[[nodiscard]] std::string format_qualification_allowlist(const std::vector<LayoutEntry>& entries);

} // namespace aa::consumer::gpu
