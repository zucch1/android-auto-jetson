// SPDX-License-Identifier: GPL-3.0-or-later
// §8 step 2's known-frame validation through the real import path: an
// offscreen GLES context on the default EGL display for each decode owner
// thread, the same import attributes and external sampler as the presenter,
// and a 1:1 readback of the known pattern's patches.
#pragma once

#include "DmabufImport.hpp"

#include <aa/consumer/gpu/KnownFrame.hpp>

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace aa::display::gpu_import {

class EglKnownFrameChecker final : public consumer::gpu::KnownFrameChecker {
public:
    // Nothing, with `error`, when the default display cannot import dma-bufs.
    [[nodiscard]] static std::shared_ptr<EglKnownFrameChecker> create(std::string& error);
    ~EglKnownFrameChecker() override;

    [[nodiscard]] const EglFacts& facts() const noexcept { return facts_; }

    [[nodiscard]] consumer::gpu::KnownFrameVerdict check(const consumer::gpu::GpuFrame& frame) override;
    void release_thread() noexcept override;

    // The calling thread's context, created on first use (0: it cannot be).
    [[nodiscard]] consumer::gpu::GraphicsContextId context_id(std::string& error);
    // What a sample did with the allocation: `touched` once it was imported,
    // `failed` when a GL error afterwards leaves completion unproven.
    struct GpuUse final {
        bool touched{};
        bool failed{};
    };
    // Imports `frame` on the calling thread and samples `region` of the visible
    // picture 1:1 into RGBA8, rows top to bottom. The import is destroyed
    // before returning; finish() proves the GPU work done.
    [[nodiscard]] bool sample(const consumer::gpu::GpuFrame& frame, const consumer::gpu::Rect& region,
                              std::vector<std::uint8_t>& rgba, std::string& error, GpuUse* use = nullptr);
    // glFinish on the calling thread's context.
    [[nodiscard]] consumer::gpu::ContextFinishWitness finish();

private:
    struct Context;
    EglKnownFrameChecker(EglFacts facts, DmabufImporter importer);
    Context* current(std::string& error);

    const EglFacts facts_;
    const DmabufImporter importer_;
    std::mutex mutex_;
    std::map<std::thread::id, std::unique_ptr<Context>> contexts_;
};

} // namespace aa::display::gpu_import
