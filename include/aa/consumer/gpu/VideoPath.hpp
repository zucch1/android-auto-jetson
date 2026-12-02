// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace aa::consumer {

// docs/gpu-video.md §10: one value per presentation row of #85.
enum class VideoPath : std::uint8_t { automatic, gpu_zero_copy, gpu_blit, gpu_upload, nvdec_cpu, software };

[[nodiscard]] std::string_view video_path_name(VideoPath path) noexcept;

// Typed refusals of the GPU paths (§2, §3, §4, §9, §14). A refusal carries a
// stable snake_case cause token so logs and the control API can tell apart,
// for example, `layout_unqualified` with cause `unknown_configuration` from
// cause `fingerprint_changed`. Values never change meaning.
enum class GpuRefusal : std::uint8_t {
    not_built,          // the backend's build switch is OFF
    runtime_missing,    // the decoder device, library or EGL extension is absent
    layout_unqualified, // §3 rule 3: no approved allowlist entry, or a failed check
    codec_unsupported,
    colour_unsupported,
    crop_unsupported,
    invalid_descriptor, // a descriptor failed its bounds or format checks
    credits_exhausted,  // §6: the presenter holds every credit of the pool
    generation_faulted, // §4/§9: the capture generation faulted; no new lease
    import_failed,      // §4: three consecutive import or bind failures
    restart_required,   // §9: recovery goes to process supervision
    not_eligible,       // §10: runnable, but not qualified for `automatic`
};

[[nodiscard]] std::string_view refusal_name(GpuRefusal code) noexcept;

struct Refusal final {
    GpuRefusal code{};
    std::string cause{};

    [[nodiscard]] friend bool operator==(const Refusal&, const Refusal&) = default;
};

[[nodiscard]] std::string describe(const Refusal& refusal);

// What a path can do right now. `runnable` means an explicit request would
// run it; `eligible_for_automatic` means §10's gates have qualified it.
struct PathStatus final {
    VideoPath path{};
    bool runnable{};
    bool eligible_for_automatic{};
    std::optional<Refusal> refusal{}; // set when !runnable
};

struct PathDecision final {
    std::optional<VideoPath> effective{};
    std::optional<Refusal> refusal{}; // an explicit path that cannot run
    // `automatic` only: every ranked path passed over before the choice, with
    // its cause (§3 rule 3, §14 "it reports every cause").
    std::vector<std::pair<VideoPath, Refusal>> skipped{};
};

// §14: qualified paths only, in this order.
inline constexpr std::array<VideoPath, 5> kAutomaticRanking{
    VideoPath::gpu_zero_copy, VideoPath::gpu_blit, VideoPath::gpu_upload, VideoPath::nvdec_cpu, VideoPath::software};

// A named path never falls back: it runs, or it is refused with its own
// reason. Only `automatic` moves down the ranking, and it records why.
[[nodiscard]] PathDecision decide_video_path(VideoPath requested, std::span<const PathStatus> statuses);

// The zero-copy row's status from its three independent causes (§2): build
// switch, runtime presence, then layout. `eligible_for_automatic` stays false
// until §10's gates pass and the owner approves the default (PR 10).
struct ZeroCopyInputs final {
    bool built{};
    std::optional<Refusal> runtime{}; // runtime_missing with its cause, or nothing
    std::optional<Refusal> layout{};  // the allowlist lookup or pool check result
};
[[nodiscard]] PathStatus zero_copy_status(const ZeroCopyInputs& inputs);

// Whether this build compiled the route A V4L2 backend (AA_ENABLE_GPU_V4L2).
[[nodiscard]] bool gpu_v4l2_backend_built() noexcept;

} // namespace aa::consumer
