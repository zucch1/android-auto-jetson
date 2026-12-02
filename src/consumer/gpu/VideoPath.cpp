// SPDX-License-Identifier: GPL-3.0-or-later
#include <aa/consumer/gpu/VideoPath.hpp>

#include <algorithm>

namespace aa::consumer {

std::string_view video_path_name(VideoPath path) noexcept {
    switch (path) {
    case VideoPath::automatic: return "automatic";
    case VideoPath::gpu_zero_copy: return "gpu_zero_copy";
    case VideoPath::gpu_blit: return "gpu_blit";
    case VideoPath::gpu_upload: return "gpu_upload";
    case VideoPath::nvdec_cpu: return "nvdec_cpu";
    case VideoPath::software: return "software";
    }
    return "unknown";
}

std::string_view refusal_name(GpuRefusal code) noexcept {
    switch (code) {
    case GpuRefusal::not_built: return "not_built";
    case GpuRefusal::runtime_missing: return "runtime_missing";
    case GpuRefusal::layout_unqualified: return "layout_unqualified";
    case GpuRefusal::codec_unsupported: return "codec_unsupported";
    case GpuRefusal::colour_unsupported: return "colour_unsupported";
    case GpuRefusal::crop_unsupported: return "crop_unsupported";
    case GpuRefusal::invalid_descriptor: return "invalid_descriptor";
    case GpuRefusal::credits_exhausted: return "credits_exhausted";
    case GpuRefusal::generation_faulted: return "generation_faulted";
    case GpuRefusal::import_failed: return "import_failed";
    case GpuRefusal::restart_required: return "restart_required";
    case GpuRefusal::not_eligible: return "not_eligible";
    }
    return "unknown";
}

std::string describe(const Refusal& refusal) {
    std::string text{refusal_name(refusal.code)};
    if (!refusal.cause.empty()) {
        text += " (cause ";
        text += refusal.cause;
        text += ')';
    }
    return text;
}

namespace {

const PathStatus* find_status(std::span<const PathStatus> statuses, VideoPath path) {
    const auto found = std::find_if(statuses.begin(), statuses.end(),
                                    [path](const PathStatus& status) { return status.path == path; });
    return found == statuses.end() ? nullptr : &*found;
}

Refusal refusal_of(const PathStatus* status) {
    if (status == nullptr) {
        return Refusal{GpuRefusal::not_built, "no_status"};
    }
    if (status->refusal) {
        return *status->refusal;
    }
    return Refusal{GpuRefusal::runtime_missing, "not_runnable"};
}

} // namespace

PathDecision decide_video_path(VideoPath requested, std::span<const PathStatus> statuses) {
    PathDecision decision;
    if (requested != VideoPath::automatic) {
        const PathStatus* status = find_status(statuses, requested);
        if (status != nullptr && status->runnable) {
            decision.effective = requested;
        } else {
            decision.refusal = refusal_of(status);
        }
        return decision;
    }
    for (const VideoPath path : kAutomaticRanking) {
        const PathStatus* status = find_status(statuses, path);
        if (status != nullptr && status->runnable && status->eligible_for_automatic) {
            decision.effective = path;
            return decision;
        }
        if (status != nullptr && status->runnable) {
            decision.skipped.emplace_back(path, Refusal{GpuRefusal::not_eligible, "not_qualified_for_automatic"});
        } else {
            decision.skipped.emplace_back(path, refusal_of(status));
        }
    }
    decision.refusal = Refusal{GpuRefusal::runtime_missing, "no_runnable_path"};
    return decision;
}

PathStatus zero_copy_status(const ZeroCopyInputs& inputs) {
    PathStatus status{VideoPath::gpu_zero_copy, false, false, std::nullopt};
    if (!inputs.built) {
        status.refusal = Refusal{GpuRefusal::not_built, "build_switch_off"};
    } else if (inputs.runtime) {
        status.refusal = inputs.runtime;
    } else if (inputs.layout) {
        status.refusal = inputs.layout;
    } else {
        status.runnable = true;
    }
    // §10: eligibility for `automatic` comes only from the qualification gates
    // and the owner's default change (PR 10). Nothing in this build grants it.
    status.eligible_for_automatic = false;
    return status;
}

bool gpu_v4l2_backend_built() noexcept {
#if defined(AA_ENABLE_GPU_V4L2) && AA_ENABLE_GPU_V4L2
    return true;
#else
    return false;
#endif
}

} // namespace aa::consumer
