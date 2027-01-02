// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Minimal real D-Bus client connection (task 21): EXTERNAL auth + Hello and the
// org.freedesktop.DBus calls for name ownership and peer credentials. Private to
// src/ipc/dbus_adapter except through BusPeerLookup. Pure POSIX sockets over
// the session bus — no external D-Bus library. All replies are parsed strictly
// by BusWire and malformed answers fail closed with a typed transport error.

#include <aa/core/Result.hpp>
#include <aa/ipc/ControlDispatcher.hpp>
#include <aa/ipc/PeerCredentials.hpp>

#include "BusOwner.hpp"
#include "BusWire.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <chrono>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace aa::ipc::dbus_adapter {

class BusConnection final {
public:
    ~BusConnection();
    BusConnection(const BusConnection&) = delete;
    BusConnection& operator=(const BusConnection&) = delete;
    BusConnection(BusConnection&& other) noexcept;
    BusConnection& operator=(BusConnection&& other) noexcept;

    // Connects to the session bus named by DBUS_SESSION_BUS_ADDRESS
    // (unix:path=... or unix:abstract=...) and completes AUTH EXTERNAL + Hello.
    // Before any byte is sent the kernel-reported socket owner (SO_PEERCRED)
    // must be admitted by `owner`, else transport_unauthorized_peer (#89 L12).
    // The server's SASL GUID must be 32 hex digits and, when the address
    // carries guid=..., equal it; otherwise nothing past AUTH is sent.
    // `descriptors` also negotiates UNIX descriptor passing, and fails without it.
    // Session/private buses admit the caller's UID or root; the system bus
    // admits only a root-owned socket.
    [[nodiscard]] static core::Result<BusConnection> connect_session(bool descriptors = false);
    [[nodiscard]] static core::Result<BusConnection> connect_system();
    [[nodiscard]] static core::Result<BusConnection> connect_private(
        std::string_view address, BusOwner owner = BusOwner::root_or_self(),
        bool descriptors = false);
    void deadline(std::chrono::steady_clock::time_point until) { deadline_ = until; }
    void clear_deadline() { deadline_.reset(); }

    [[nodiscard]] const BusName& unique_name() const noexcept { return unique_name_; }

    // org.freedesktop.DBus.RequestName with DBUS_NAME_FLAG_DO_NOT_QUEUE:
    // binds the name or fails typed - the request is NEVER queued, so a
    // refused requester can not inherit the name later. Fails when not owned.
    [[nodiscard]] core::Result<void> request_name(const BusName& name);
    [[nodiscard]] core::Result<void> release_name(const BusName& name);
    // org.freedesktop.DBus.AddMatch: subscribes this connection to the given
    // match rule (standard daemon interface, required to receive signals).
    [[nodiscard]] core::Result<void> add_match(std::string_view rule);
    // Several AddMatch calls in one round trip; the first failure is returned.
    [[nodiscard]] core::Result<void> add_matches(std::span<const std::string_view> rules);
    // An empty value means the daemon explicitly reported NameHasNoOwner.
    [[nodiscard]] core::Result<std::optional<BusName>> find_name_owner(const BusName& name);
    [[nodiscard]] core::Result<BusName> get_name_owner(const BusName& name);
    [[nodiscard]] core::Result<bool> name_has_owner(const BusName& name);
    [[nodiscard]] core::Result<std::uint32_t> get_connection_unix_uid(const BusName& name);
    [[nodiscard]] core::Result<std::uint32_t> get_connection_unix_pid(const BusName& name);

    // Poll handle for caller-driven dispatch loops (same pattern as the video
    // channel's native_handle()): readable when read_message() will not block.
    [[nodiscard]] int native_handle() const noexcept { return fd_; }

    // Reads the next message off the bus (bounded strict framing). A fully
    // drained oversize/big-endian frame returns transport_message_dropped;
    // callers must continue rather than treating that result as bus loss.
    // Malformed or incomplete framing closes the connection before returning.
    // Resumes a frame that try_read_message() left incomplete.
    [[nodiscard]] core::Result<ParsedMessage> read_message(bool sensitive = false);

    // Non-blocking read_message(): consumes only bytes already on the socket,
    // at most kMaxMessageBytes per call. Empty means no complete frame is
    // available yet; a partial frame is kept and resumed by the next read of
    // either kind. A partial frame that gains no byte for the I/O timeout
    // closes the connection, as it does for the blocking read.
    [[nodiscard]] core::Result<std::optional<ParsedMessage>> try_read_message();

    // True while a partial frame is buffered between reads.
    [[nodiscard]] bool frame_pending() const noexcept { return inbound_.head_filled != 0; }
    // When a pending partial frame that gains no byte counts as stalled; a
    // non-blocking read at or after it closes the connection.
    [[nodiscard]] std::chrono::steady_clock::time_point stall_deadline() const noexcept;

    // Per-connection diagnostic count of complete frames drained and dropped.
    [[nodiscard]] std::uint64_t dropped_messages() const noexcept { return dropped_messages_; }

    // Fire-and-forget send of one already-assembled message (signal emission
    // and test reply injection). The serial is allocated from this
    // connection's counter and returned so replies can be matched.
    [[nodiscard]] core::Result<std::uint32_t> send_message(MessageType type,
                                                           const MessageWriter& message, bool sensitive = false);
    // One nonblocking write for small calls. A partial write closes the
    // connection to avoid leaving a truncated frame ahead of future calls.
    [[nodiscard]] core::Result<std::uint32_t> try_send_message(MessageType type,
                                                               const MessageWriter& message);

    // Waits for the method return/error answering `serial`, accepting ONLY
    // messages whose daemon-stamped sender equals `expected_sender` and whose
    // destination is this connection. Forged replies (matching serial, wrong
    // sender/destination) are never accepted and are counted; an exhaustion
    // or timeout after forged candidates is a typed transport_unauthorized_peer.
    [[nodiscard]] core::Result<ParsedMessage> await_reply(std::uint32_t serial,
                                                          const BusName& expected_sender, bool sensitive = false);

    // await_reply() for whichever of `serials` is answered first.
    [[nodiscard]] core::Result<ParsedMessage> await_any_reply(std::span<const std::uint32_t> serials,
                                                              const BusName& expected_sender,
                                                              bool sensitive = false);

    // Sends a dispatch-boundary reply (typed body) addressed to `destination`.
    [[nodiscard]] core::Result<void> send_reply(std::uint32_t reply_serial,
                                                const BusName& destination,
                                                const OutboundReply& reply);

private:
    // One frame in progress, kept across reads so a non-blocking read can stop
    // at any byte. `bytes` holds the whole frame once the fixed header is in;
    // a frame being dropped only counts the bytes still to drain.
    struct Inbound final {
        std::array<std::uint8_t, 16> head{};
        std::size_t head_filled{0};
        bool framed{false};
        bool dropping{false};
        std::size_t drain_remaining{0};
        std::vector<std::uint8_t> bytes{};
        SharedFd descriptor{};
        std::size_t filled{0};
        std::chrono::steady_clock::time_point last_progress{};
    };

    BusConnection() = default;

    // Sends one method call to the bus daemon and returns its reply.
    [[nodiscard]] core::Result<ParsedMessage> call(std::string_view member,
                                                   std::string_view body_signature,
                                                   MessageWriter body);
    [[nodiscard]] core::Result<void> authenticate(std::string_view expected_guid, bool descriptors);
    [[nodiscard]] core::Result<std::string> read_line();
    // Advances the current frame; empty only when `blocking` is false.
    [[nodiscard]] core::Result<std::optional<ParsedMessage>> next_message(bool blocking);
    void reset_inbound() noexcept;
    void close_connection() noexcept;

    int fd_{-1};
    std::uint32_t next_serial_{1};
    std::uint64_t dropped_messages_{0};
    BusName unique_name_{};
    std::optional<std::chrono::steady_clock::time_point> deadline_;
    // Opt-in survives timeout, skipped/malformed replies and serial reuse. Only
    // closing this connection proves no late sensitive reply can remain.
    bool sensitive_receive_{};
    bool descriptors_{};
    Inbound inbound_{};
};

// Maps a daemon-delivered message to the dispatch boundary input. The caller
// identity comes EXCLUSIVELY from the daemon-stamped sender field.
[[nodiscard]] aa::ipc::IncomingCall to_incoming_call(const ParsedMessage& message);

} // namespace aa::ipc::dbus_adapter
