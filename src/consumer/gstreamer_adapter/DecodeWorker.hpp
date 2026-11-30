// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/consumer/Decode.hpp>
#include <thread>

namespace aa::consumer {

class DecodeHelper::Worker final {
public:
    using OpenBackend = std::function<core::Result<DecodeHelper>(DecodeConfig, const OpenProgress&)>;

    [[nodiscard]] static core::Result<DecodeHelper> open(DecodeConfig config, OpenBackend open_backend
#ifdef AA_DECODE_HELPER_TEST_CLOCK
        , const DecodeWorkerTestHooks* hooks = nullptr
#endif
    );
    ~Worker();

    [[nodiscard]] core::Result<void> submit(const ipc::VideoAccessUnit& unit);
    [[nodiscard]] core::Result<void> end_of_stream();
    [[nodiscard]] core::Result<std::size_t> pump(core::Milliseconds wait);
    void close() noexcept;
    [[nodiscard]] bool closed() const noexcept;
    [[nodiscard]] const DecodeReport& report() const noexcept;

private:
    struct State;
    explicit Worker(DecodeConfig& config);

    std::thread thread_;
    FrameCallback on_frame_;
    DecodeCompletionObserver on_completion_;
    std::shared_ptr<State> state_;
    // Only the caller accesses this snapshot, including during callbacks. The
    // worker and a concurrent close() publish through State's mutex instead.
    mutable DecodeReport report_{};
};

} // namespace aa::consumer
