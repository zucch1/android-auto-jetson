// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "probe_run.hpp"

#include <aa/consumer/gpu/PlatformProbe.hpp>

namespace aa::gpu_probe {

inline void record_platform_fingerprint(RunConfig& config, const consumer::gpu::FingerprintResult& platform) {
    if (!platform.fingerprint) {
        std::string reason = "platform fingerprint unavailable";
        if (platform.refusal) {
            reason += ": " + platform.refusal->cause;
        }
        config.platform_incomplete_reasons.push_back(std::move(reason));
        return;
    }

    const auto& fingerprint = *platform.fingerprint;
    config.platform_fingerprint = fingerprint.canonical();
    if (fingerprint.module.empty()) {
        config.platform_incomplete_reasons.emplace_back("platform fingerprint missing module");
    }
    if (fingerprint.decoder_library.empty()) {
        config.platform_incomplete_reasons.emplace_back("platform fingerprint missing decoder_library");
    }
    if (fingerprint.decoder_library_digest.empty()) {
        config.platform_incomplete_reasons.emplace_back("platform fingerprint missing decoder_library_digest");
    }
}

} // namespace aa::gpu_probe
