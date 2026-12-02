// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <utility>

namespace aa::display::quick_video {

// Shared by the mock lease and upload textures. Beginning even a failed use
// invalidates the previous proof. An unused allocation can be returned at once.
template<class Proof>
class LatestUse final {
public:
    void begin() {
        submitted_ = true;
        proof_ = {};
    }

    void cover(Proof proof) { proof_ = std::move(proof); }
    template<class Covered>
    [[nodiscard]] bool reusable(Covered covered) const {
        return !submitted_ || (proof_ && covered(proof_));
    }
    [[nodiscard]] const Proof& proof() const { return proof_; }

private:
    bool submitted_{};
    Proof proof_{};
};

} // namespace aa::display::quick_video
