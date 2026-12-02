// SPDX-License-Identifier: GPL-3.0-or-later
// Deterministic clock injection for DecodeHelper pump tests. This header is
// not installed and is only meaningful when AA_DECODE_HELPER_TEST_CLOCK is
// defined, which only the aareceiver-consumer-testclock test library does; the
// production aareceiver-consumer library is built without it and contains no
// clock seam at all.
#pragma once

#ifndef AA_DECODE_HELPER_TEST_CLOCK
#error "DecodeTestAccess.hpp is test-only: define AA_DECODE_HELPER_TEST_CLOCK (aareceiver-consumer-testclock)"
#endif

#include <aa/consumer/Decode.hpp>

#include <utility>

namespace aa::consumer {

struct DecodeWorkerTestHooks final {
    std::function<std::chrono::steady_clock::time_point()> clock;
    std::function<void(std::optional<ErrorCode>)> after_open;
    std::function<void(const ipc::VideoAccessUnit&)> before_submit;
    std::function<void(DecodeHelper&, core::Milliseconds)> before_pull;
    std::function<void()> before_publish;
};

class DecodeHelperTestAccess final {
public:
    [[nodiscard]] static core::Result<DecodeHelper> open(DecodeConfig config, DecodeHelper::Now now) {
        return DecodeHelper::open_with_clock(std::move(config), std::move(now));
    }

    [[nodiscard]] static core::Result<DecodeHelper> open(DecodeConfig config, DecodeHelper::Now now,
                                                         const DecodeWorkerTestHooks& hooks) {
        return DecodeHelper::open_with_clock(std::move(config), std::move(now), &hooks);
    }

    // Exercise the upload adapter with host software decoding and no NVMM conversion.
    [[nodiscard]] static core::Result<DecodeHelper> open_software_upload(DecodeConfig config) {
        config.backend = DecodeBackend::software;
        config.gpu_upload = true;
        return DecodeHelper::open_local(std::move(config), std::chrono::steady_clock::now, {}, true);
    }

    // Queue a pipeline ERROR message as a decoder failure arriving "now", so a
    // test can land it at an exact point inside pump() (via the injected
    // clock) instead of racing a real decoder error.
    static void post_pipeline_error(DecodeHelper& helper);
    static bool sample_arrived(DecodeHelper& helper, std::uint64_t pts);
};

} // namespace aa::consumer
