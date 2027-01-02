// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/ipc/ResourceGrants.hpp>

namespace aa::wireless_receiver {

// AA's startup proof for `audio` (docs/audio-handoff.md §7.3). Only holders of
// ScreenBaseline's socket can hold an audio endpoint, so the same lease proves
// both. An `audiod` that outlived the old endpoint is infotainment's to retire.
class AudioBaseline final {
public:
    // `lease` is ScreenBaseline::descriptor(). `in_use`: this process has an
    // audio endpoint or any AudioRenderWorker, or a wired worker or probe is
    // running or exiting. True once `audio` needs no startup proof any more.
    [[nodiscard]] static bool poll(ipc::ResourceGrantCore& grants, int lease, bool in_use) {
        const auto fence = grants.pending_retire_fence(ipc::ResourceKind::audio);
        if (!fence || fence->grant.grant) return true;
        return lease >= 0 && !in_use && grants.report_baseline_clean(*fence).has_value();
    }
};

} // namespace aa::wireless_receiver
