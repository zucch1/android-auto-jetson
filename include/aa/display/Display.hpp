// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/consumer/Decode.hpp>
#include <aa/core/Result.hpp>
#include <aa/core/Time.hpp>
#include <aa/ipc/ControlBusClient.hpp>
#include <aa/ipc/InputChannel.hpp>
#include <aa/ipc/InputSocket.hpp>
#include <aa/ipc/VideoChannel.hpp>
#include <aa/protocol/Protocol.hpp>

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <variant>

namespace aa::display {

// Normalized input seam (the todo-26 input shape): keyboard/D-pad key events
// with Android keycodes and mouse-to-touch events in absolute viewport
// pixels. The canonical definitions live with the task-24 input transport
// (aa/ipc/InputSocket.hpp - see the owner ruling on input transport) because
// that is where todo 26's receiver-side endpoint consumes them; they are
// re-exported here so the display seam keeps one name and one concept. The
// Qt widget normalizes its input into this shape and delivers it to an
// InputSink (the shipped sink is the socket InputSender; in-memory sinks are
// test artifacts only). No vehicle sensor state is ever fabricated here.
using ipc::InputEvent;
using ipc::InputSink;
using ipc::KeyEvent;
using ipc::TouchEvent;
using ipc::TouchAction;

// Minimal test-display controls (task 24 F2): the dummy display's keyboard
// shortcuts request projection start/stop through this seam. The app wires it
// to the REAL contract methods on DisplayController (start_projection /
// stop_projection); nothing here bypasses the contract.
class ProjectionControl {
public:
    virtual ~ProjectionControl() = default;
    ProjectionControl() = default;
    ProjectionControl(const ProjectionControl&) = delete;
    ProjectionControl& operator=(const ProjectionControl&) = delete;
    ProjectionControl(ProjectionControl&&) = delete;
    ProjectionControl& operator=(ProjectionControl&&) = delete;

    virtual void on_start_projection() = 0;
    virtual void on_stop_projection() = 0;
};

// Display lifecycle as the dummy consumer shows it: no receiver -> unavailable
// (a shown state in which nothing is started), registered -> idle,
// projecting -> projecting, and unconfirmed StopProjection -> stop_failed.
// stop_failed is a shown, recoverable state: the projection may still be
// active remotely, so a new start is prohibited (no second remote
// StartProjection) while a stop retry is allowed; recovery re-runs the stop
// and only a confirmed stop releases the media path and returns idle.
enum class DisplayState { unavailable, idle, projecting, stop_failed };

[[nodiscard]] constexpr std::string_view to_string(DisplayState state) noexcept {
    switch (state) {
    case DisplayState::unavailable: return "unavailable";
    case DisplayState::idle: return "idle";
    case DisplayState::projecting: return "projecting";
    case DisplayState::stop_failed: return "stop_failed";
    }
    return "unknown";
}

// Decoded-frame presentation seam (the Qt widget implements it).
class FrameTarget {
public:
    virtual ~FrameTarget() = default;
    FrameTarget() = default;
    FrameTarget(const FrameTarget&) = delete;
    FrameTarget& operator=(const FrameTarget&) = delete;
    FrameTarget(FrameTarget&&) = delete;
    FrameTarget& operator=(FrameTarget&&) = delete;

    virtual void on_frame(const consumer::DecodedFrame& frame) = 0;
    // A decode session (stream) started with this generation, or the current
    // one ended (0). Frames of a new generation follow. Default: ignored.
    virtual void on_video_stream(std::uint64_t generation) { static_cast<void>(generation); }
};

// Decode-session seam: production wraps aa::consumer::DecodeHelper; tests
// inject fakes so "the helper was never started" is assertable on the
// receiver-absent path. One thread at a time drives a session.
class DecodeSession {
public:
    virtual ~DecodeSession() = default;
    DecodeSession() = default;
    DecodeSession(const DecodeSession&) = delete;
    DecodeSession& operator=(const DecodeSession&) = delete;
    DecodeSession(DecodeSession&&) = delete;
    DecodeSession& operator=(DecodeSession&&) = delete;

    [[nodiscard]] virtual core::Result<void> submit(const ipc::VideoAccessUnit& unit) = 0;
    [[nodiscard]] virtual core::Result<void> end_of_stream() = 0;
    [[nodiscard]] virtual core::Result<std::size_t> pump(core::Milliseconds wait) = 0;
    // Live decode statistics for the display's existing telemetry/status
    // output. Test sessions without statistics retain the zero report.
    [[nodiscard]] virtual const consumer::DecodeReport& report() const noexcept {
        static const consumer::DecodeReport empty{};
        return empty;
    }
    virtual void close() noexcept = 0;
};

using DecodeSessionFactory =
    std::function<core::Result<std::unique_ptr<DecodeSession>>(const consumer::DecodeConfig&)>;

// The production factory: opens the real todo-23 consumer helper.
[[nodiscard]] DecodeSessionFactory helper_decode_sessions();

struct DisplayConfig final {
    ipc::BusName consumer_name{};
    ipc::Viewport viewport{};
    protocol::VideoProfile caps{1280, 720, 30};
    ipc::VideoEndpointObserver on_video_endpoint{};
    consumer::DecodeCompletionObserver on_decode_completion{};
    std::function<void(std::string)> on_diagnostic{};
    std::function<std::chrono::steady_clock::time_point()> clock{};
    // Called when a reopen (a live path switch, a profile change) has opened
    // the new decode session and closed the one it replaces. An error fails
    // the reopen: the new session closes too and pump() returns the error.
    // The reference display returns restart_required when the replaced
    // session's teardown did not finish (review of #366).
    std::function<core::Result<void>()> after_decoder_replaced{};
    // How long start_projection() keeps trying to reach the video socket. The
    // receiver answers StartProjection before it listens, and the wired one
    // accepts only after it has opened the phone link (2 to 3 s on a restart).
    core::Milliseconds video_connect_budget{5000};
    // Managed mode (docs/resource-handoff.md §3.2): attach only the screen
    // beside the registered consumer. The controller then never registers and
    // sends no StartProjection, StopProjection or viewport; attach() fails
    // with session_illegal_transition unless the receiver is managed. When the
    // receiver closes the video socket the media is released and the state is
    // unavailable, so the owner attaches again. The shipped reference display
    // never sets this.
    bool screen_only{false};
};

// Dummy display consumer (task 24). Projection control ALWAYS travels the
// real todo-21 contract (RegisterConsumer / StartProjection / StopProjection /
// GetState / SetDisplayViewport through ControlBusClient); decoded frames come
// from the todo-22 video channel through the todo-23 helper; input events go
// to the todo-26 seam at the widget. Threading: caller-driven, one thread at a
// time per instance (the helper's pump-delivers-on-caller-thread rule).
class DisplayController final {
public:
    struct Deps final {
        ipc::ControlBusClient& control;
        DecodeSessionFactory decode_sessions{helper_decode_sessions()};
        FrameTarget& frames;
    };

    // Attaches through the REAL contract. Receiver absent -> the returned
    // controller is in state unavailable (a shown state, never an error) and
    // no decode helper, video channel or AP is ever started. Receiver present
    // -> RegisterConsumer + SetDisplayViewport -> state idle. Contract
    // rejection (e.g. an already-registered consumer) is a typed error.
    [[nodiscard]] static core::Result<DisplayController> attach(Deps deps, DisplayConfig config);

    ~DisplayController();
    DisplayController(const DisplayController&) = delete;
    DisplayController& operator=(const DisplayController&) = delete;
    DisplayController(DisplayController&& other) noexcept;
    DisplayController& operator=(DisplayController&& other) noexcept;

    [[nodiscard]] DisplayState state() const noexcept;
    [[nodiscard]] core::ConsumerId consumer() const noexcept;
    // Matches the unique bus name used by the active registration.
    [[nodiscard]] bool attached_to(const ipc::BusName& receiver) const noexcept;
    [[nodiscard]] std::uint64_t frames_presented() const noexcept;
    [[nodiscard]] bool helper_started() const noexcept;
    // Zero report when no decode session is active. The reference is valid
    // until the next media-path release and is refreshed by decode pumping.
    [[nodiscard]] const consumer::DecodeReport& decode_report() const noexcept;
    // Apply now (#221, contract 1.10.0): close the decoder at the next IDR and
    // open one through the factory with a fresh decode plan, inside the same
    // projection, and ask the receiver for that IDR now (a receiver with a
    // live path switch pending forces it with a focus transition). With no
    // decoder running, pump() repeats that request until one opens.
    // Projecting only.
    [[nodiscard]] core::Result<void> reopen_at_next_idr();

    // StartProjection through the contract, then connect the todo-22 video
    // channel and open the todo-23 decode session. On any failure the
    // contract projection is rolled back and the typed ORIGINAL error is
    // returned (a failed rollback stop is reconciled through GetState and may
    // leave the controller in stop_failed / unavailable, never a false idle).
    // Only the idle state may start: a stop_failed controller is prohibited
    // from requesting a new remote StartProjection until a stop is confirmed.
    // With the managed video settings, wait for the first stream profile before
    // opening the decoder. Legacy sockets still use DisplayConfig::caps.
    // A failed plan lookup requests a fresh keyframe without replacing the decoder.
    void defer_decode_until_video(std::function<core::Result<void>()> acquire_plan = {}) noexcept;
    [[nodiscard]] core::Result<void> start_projection(const ipc::VideoSocketPath& video_socket);
    // StopProjection through the contract and release the video/decode path.
    // Accepted from projecting and stop_failed (the recovery retry). Success
    // releases the media and lands idle. Failure keeps the ORIGINAL error for
    // the caller and reconciles exactly once through get_state(): same
    // consumer stopped -> release media, idle (the failure is still reported);
    // still projecting or the reconciliation itself failed -> media retained,
    // stop_failed; different/zero consumer -> media released, consumer id
    // cleared, unavailable. The reconciliation bus exchange runs ONLY after a
    // stop failure (never per pump/tick).
    [[nodiscard]] core::Result<void> stop_projection();

    // Apply a fresh state snapshot after a receiver-initiated projection stop.
    void observe_projection_state(ipc::StateSnapshot snapshot) noexcept;

    // Drains the video channel into the decode helper and presents decoded
    // frames to the FrameTarget; returns the frames presented this call.
    // Retryable ipc_queue_full submission retains exactly one complete AU and
    // resubmits it unchanged before any later receive. While that slot is
    // occupied, later units remain in the video socket (source backpressure),
    // never in an unbounded controller queue. IDR-resync discards and other
    // submission failures are not retried. EOS is observed after a pending AU
    // settles; stop/shutdown releases it with the rest of the media path.
    // Allowed in projecting and (media retained) stop_failed under the SAME
    // video/session preconditions; pump never creates a decoder or session.
    // With defer_decode_until_video, a deferred open that fails before its
    // first shown picture (#487) returns its fault and keeps the projection
    // without a decoder until reopen_at_next_idr(). If that reopen was already
    // requested the failure belongs to a replaced plan and is not returned.
    [[nodiscard]] core::Result<std::size_t> pump(core::Milliseconds wait);

    // Discard the local session after the receiver loses the contract name.
    // The caller can then destroy the client to release its consumer name.
    void receiver_lost() noexcept;

    // Contract teardown (StopProjection + UnregisterConsumer, best effort)
    // plus helper/channel release; idempotent.
    void shutdown() noexcept;

    struct Impl;

private:
    explicit DisplayController(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

// TEST-ONLY local autostart (NEVER production). The dummy display may come up
// without interactive steps ONLY through this gate; production autostart is
// out of scope (the future infotainment handoff is todo 44) and NOTHING in
// this repository installs a systemd, XDG or desktop autostart entry. The
// gate marker must match exactly or the call fails closed.
struct TestOnlyAutostart final {
    static constexpr std::string_view kMarker{"test-only"};
    std::string_view marker{};
    ipc::VideoSocketPath video_socket{};
    // Bench setup after registration, before the receiver can start a link.
    std::function<core::Result<void>(ipc::ControlBusClient&)> before_start{};
};

[[nodiscard]] inline bool is_test_only(const TestOnlyAutostart& gate) noexcept {
    return gate.marker == TestOnlyAutostart::kMarker;
}

// TEST-ONLY end-to-end bring-up without interactive steps: attach, register,
// report viewport and request projection. Refuses with invalid_argument
// unless is_test_only(gate); never installs any autostart entry.
[[nodiscard]] core::Result<DisplayController> attach_test_only_autostart(
    const TestOnlyAutostart& gate, DisplayController::Deps deps, DisplayConfig config);

} // namespace aa::display
