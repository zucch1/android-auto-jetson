// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/app/WirelessReceiver.hpp>

#include <functional>

namespace aa::wireless_receiver {

// The control bus's session_active predicate. ControlService reads it only to
// answer RequestIdrRecovery, so it is true only when a recovery would be
// dispatched: the wireless session's video is projecting (#204). A session in
// `degraded`, or one still negotiating without video, refuses the request
// instead of answering OK and sending nothing.
[[nodiscard]] inline std::function<bool()> standalone_idr_gate(const app::WirelessReceiver& receiver) {
    return [&receiver] { return receiver.video_projecting(); };
}

// Projection mode: a running wired worker takes the request too (the
// supervisor forwards it). The worker answers for its own session.
template <class WiredWorker>
[[nodiscard]] std::function<bool()> projection_idr_gate(const app::WirelessReceiver& receiver,
                                                       WiredWorker& wired) {
    return [&receiver, &wired] { return receiver.video_projecting() || wired.running(); };
}

} // namespace aa::wireless_receiver
