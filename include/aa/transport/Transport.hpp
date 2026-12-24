// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/core/Cancellation.hpp>
#include <aa/core/Deadline.hpp>
#include <aa/core/Result.hpp>

#include <chrono>
#include <cstddef>
#include <functional>
#include <optional>
#include <span>
#include <vector>

namespace aa::transport {

// Transport boundary: a framed-message channel between the receiver and one
// phone. Every send/receive crosses this interface as exactly one complete
// frame; socket bytes, USB transfers and TLS records never leak past it.
//
// Ownership: implementations own their file descriptor / USB handle / SSL
// object exclusively. The session owns the Transport instance and is the only
// caller of open/send/receive/close (session thread); an implementation may
// use an internal I/O thread but must not hand raw handles to anyone.
// Request cancellation from another thread, then join the session operation
// before close/destruction. Arbitrary concurrent close/send/receive is unsupported.
// DNS/connect/listen/accept factories remain synchronous and are not cancellable.
//
// Error contract: all failures surface as aa::Error. Malformed or oversize
// inbound data returns transport_malformed_frame / transport_oversize_frame
// and leaves the channel closed, never partially consumed and never with
// unbounded allocation.
//
// Implementation seam: USB/AOA, TCP and TLS adapters live under
// src/**/*_adapter/ and are the only place external headers (OpenSSL, libusb,
// AASDK transport types) may appear. This public interface stays free of them.
enum class Kind { usb_aoa, tcp, tls };

class Transport {
public:
    virtual void set_io_deadline(core::Deadline::Clock::time_point) noexcept {}
    // Opt-in: invoked on the I/O owner between blocking transfers. May process
    // control/store work and request cancellation, but MUST NOT close, replace,
    // destroy or recursively operate the transport. Empty preserves other callers.
    // NOLINTNEXTLINE(performance-unnecessary-value-param): overrides take ownership.
    virtual void set_io_checkpoint(std::function<void()> checkpoint) { (void)checkpoint; }
    virtual void set_io_checkpoint_interval(std::chrono::milliseconds interval) noexcept {
        (void)interval;
    }
    // Opt-in: end the channel with transport_peer_silent once it has listened this long without
    // one byte from the peer, in a receive or in a blocked send. No limit means never.
    // False: this transport cannot, so its peer needs no pings from the session.
    [[nodiscard]] virtual bool set_peer_silence_limit(std::optional<std::chrono::milliseconds> limit) noexcept {
        (void)limit;
        return false;
    }
    virtual ~Transport() = default;
    Transport() = default;
    Transport(const Transport&) = delete;
    Transport& operator=(const Transport&) = delete;
    Transport(Transport&&) = delete;
    Transport& operator=(Transport&&) = delete;

    [[nodiscard]] virtual Kind kind() const noexcept = 0;

    // Binds this channel to the session cancellation token. Idempotent open.
    virtual core::Result<void> open(core::CancellationToken cancellation) = 0;

    // One complete bounded frame out. USB loopback queue saturation returns
    // transport_queue_full. TCP/TLS backpressure waits for space until cancelled;
    // it does not promise queue_full or a send deadline without a stop request.
    virtual core::Result<void> send(std::span<const std::byte> frame) = 0;

    // One complete frame in, or a typed error. Returns core::cancelled once the
    // bound cancellation token fires; peer EOF returns transport_closed (TLS
    // truncation may return transport_io). Any failure terminally closes it.
    virtual core::Result<std::vector<std::byte>> receive() = 0;

    // Opt-in bounded receive on the same I/O owner as receive(). nullopt means
    // idle/yield, NOT EOF or timeout: input and partial/queued frames stay live.
    // May yield early (including after partial progress); until bounds this call,
    // not the channel lifetime. Cancellation and actual I/O failures stay terminal.
    // Unsupported transports explicitly fail rather than falling back to receive().
    [[nodiscard]] virtual core::Result<std::optional<std::vector<std::byte>>>
    poll_receive(core::Deadline::Clock::time_point until) {
        (void)until;
        return Error{ErrorCode::transport_unavailable};
    }

    virtual void close() noexcept = 0;
};

} // namespace aa::transport
