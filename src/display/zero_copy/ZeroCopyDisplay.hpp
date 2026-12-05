// SPDX-License-Identifier: GPL-3.0-or-later
// The reference display's route A wiring (--video-path=gpu_zero_copy): the
// machine's runtime and admission, and zero-copy decode sessions behind the
// DisplayController's decode seam. No Qt.
#pragma once

#include <aa/consumer/gpu/ZeroCopySession.hpp>
#include <aa/display/Display.hpp>

#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <variant>

namespace aa::display::zero_copy {

struct Setup final {
    consumer::gpu::ZeroCopyRuntime runtime;
    std::string library;     // the resolved libv4l2 (§15)
    std::string fingerprint; // PlatformFingerprint::canonical()
    bool qualification{};    // provisional entries from the operator's file
};

struct SetupFailure final {
    ErrorCode code{};
    std::string message; // "gpu_zero_copy: <refusal>", never empty
};

// Builds route A on this machine and admits every profile: not_built unless
// AA_ENABLE_GPU_V4L2, then runtime (libv4l2, EGL on the default display, the
// platform fingerprint, the decoder device), then layout. Without
// `qualification_allowlist` only the shipped, owner-approved allowlist is used.
// With it, ONLY that file's provisional entries, opened with the qualification
// harness's admission: an operator's explicit hardware test, never a default.
// Enable pre-warm when the caller is starting the selected zero-copy path.
[[nodiscard]] std::variant<Setup, SetupFailure> prepare(const std::optional<std::string>& qualification_allowlist,
                                                        std::span<const protocol::VideoProfile> profiles,
                                                        bool enable_prewarm = false);

struct SessionHooks final {
    std::function<void(std::string)> on_event{};          // telemetry lines; must not block
    std::function<void(std::uint64_t)> on_detach{};       // §9 step 2, to the presenter
};

// Zero-copy sessions: each frame reaches DecodeConfig::on_frame with
// DecodedFrame::gpu set. A terminal fault is reported as worker_fault, so the
// controller releases the media path.
[[nodiscard]] DecodeSessionFactory decode_sessions(consumer::gpu::ZeroCopyRuntime runtime, SessionHooks hooks,
                                                   consumer::gpu::ZeroCopyTiming timing = {});

} // namespace aa::display::zero_copy
