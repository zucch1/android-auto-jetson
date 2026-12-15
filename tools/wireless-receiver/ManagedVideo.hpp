// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Single supervisor-owned video connection for the lifetime of a managed
// projection request. Workers (out-of-process wired worker via SCM_RIGHTS,
// in-process wireless Runtime via borrow()) borrow the socket without SHUT_WR
// ownership while sharing monotonic frame/sequence counters across restarts
// and wired<->wireless handoffs.

#include <aa/core/Error.hpp>
#include <aa/core/Result.hpp>
#include <aa/core/Time.hpp>
#include <aa/ipc/ControlService.hpp>
#include <aa/ipc/VideoChannel.hpp>

#include <cstdint>
#include <functional>
#include <optional>
#include <utility>

namespace aa::wireless_receiver {

class ManagedVideoBroker final {
public:
    using ErrorReporter = std::function<void(const char*, ErrorCode)>;

    ManagedVideoBroker() = default;

    void set_error_reporter(ErrorReporter reporter) {
        on_error_ = std::move(reporter);
    }

    // Managed mode (§4.4): serialize video attachments with strictly increasing
    // generations. When an active attachment ends (EOF, crash, replacement, or
    // revoke), any subsequent attachment waits inactive until confirm_retired()
    // is called for the old generation. Standalone (false, default) is unchanged.
    void set_serialized(bool enabled) noexcept {
        serialized_ = enabled;
    }
    [[nodiscard]] bool serialized() const noexcept { return serialized_; }

    // Non-blocking poll of the owned endpoint and listener:
    // 1. Detect peer loss on the held connection and close it cleanly.
    // 2. Poll the listener (0 ms accept wait, 2 s internal pending-handshake
    //    deadline). Ensures the server prepares its size-sealed shared
    //    stream-counter memfd BEFORE sending its AAL1 record so counter setup
    //    failures close the socket before handshake completion. After sending
    //    AAL1, the peer's record can still time out, fail to read or validate,
    //    or fail negotiation or socket budget setup.
    // Returns true when the held connection changed (cleared or replaced).
    bool poll(ipc::VideoServer& server) {
        bool changed = false;
        if (connection_.has_value() && connection_->peer_closed()) {
            close_active_connection();
            changed = true;
        }
        if (waiting_.has_value() && waiting_->peer_closed()) {
            waiting_->close();
            waiting_.reset();
            waiting_state_fd_ = -1;
            waiting_attachment_ = 0;
        }
        if (!server.closed()) {
            server.set_prepare_shared_state(true);
            if (serialized_) {
                server.set_next_attachment_generation(next_attachment_);
                const auto server_next = server.next_attachment_generation();
                if (server_next > next_attachment_) {
                    next_attachment_ = server_next;
                }
            }
            const bool was_pending = server.has_pending_handshake();
            auto accepted = server.accept_consumer(core::Milliseconds{0});
            if (serialized_) {
                const auto server_next = server.next_attachment_generation();
                if (server_next > next_attachment_) {
                    next_attachment_ = server_next;
                }
            }
            if (accepted.has_value()) {
                if (serialized_ && accepted.value().attachment_generation() == 0) {
                    report_error("video attachment generation",
                                 ErrorCode::protocol_negotiation_failed);
                    accepted.value().close();
                    return changed;
                }
                auto prepared = accepted.value().prepare_shared_state();
                if (prepared.has_value()) {
                    if (!serialized_) {
                        if (connection_.has_value()) {
                            connection_->close();
                        }
                        connection_.emplace(std::move(accepted.value()));
                        state_fd_ = prepared.value();
                        ++generation_;
                        changed = true;
                    } else {
                        const std::uint64_t id = accepted.value().attachment_generation();
                        if (id >= next_attachment_) {
                            next_attachment_ = id + 1;
                        }
                        if (connection_.has_value()) {
                            close_active_connection();
                            changed = true;
                        }
                        if (retiring_attachment_ != 0) {
                            if (waiting_.has_value()) {
                                waiting_->close();
                            }
                            waiting_.emplace(std::move(accepted.value()));
                            waiting_state_fd_ = prepared.value();
                            waiting_attachment_ = id;
                        } else {
                            connection_.emplace(std::move(accepted.value()));
                            state_fd_ = prepared.value();
                            active_attachment_ = id;
                            active_was_used_ = false;
                            ++generation_;
                            changed = true;
                        }
                    }
                } else {
                    report_error("video shared state", prepared.error().code());
                    accepted.value().close();
                }
            } else if (accepted.error().code() != ErrorCode::timeout ||
                       (was_pending && !server.has_pending_handshake())) {
                report_error("video consumer accept", accepted.error().code());
            }
        }
        return changed;
    }

    // Mark the current active attachment as having been admitted to the open
    // screen gate (so ending it requires ConfirmScreenRetired).
    void mark_active_used() noexcept {
        if (serialized_ && has_connection() && active_attachment_ != 0) {
            active_was_used_ = true;
        }
    }

    // Close the active connection immediately (e.g. on screen revoke or session
    // end) and move its generation to retiring_attachment_ if it was used.
    void retire_active() noexcept {
        if (connection_.has_value()) {
            close_active_connection();
        }
    }

    // Called once ConfirmScreenRetired and receiver gate-close proof have both
    // settled retiring_attachment_. Promotes any waiting attachment to active.
    bool confirm_retired(std::uint64_t attachment) noexcept {
        if (!serialized_ || retiring_attachment_ == 0 || retiring_attachment_ != attachment) {
            return false;
        }
        retiring_attachment_ = 0;
        if (waiting_.has_value()) {
            if (waiting_->peer_closed()) {
                waiting_->close();
                waiting_.reset();
                waiting_state_fd_ = -1;
                waiting_attachment_ = 0;
                return false;
            }
            connection_ = std::move(waiting_);
            waiting_.reset();
            state_fd_ = std::exchange(waiting_state_fd_, -1);
            active_attachment_ = std::exchange(waiting_attachment_, 0);
            active_was_used_ = false;
            ++generation_;
            return true;
        }
        return false;
    }

    // End the current consumer connection (marks retired + sends SHUT_WR -> clean
    // EOF), abort any pending half-completed handshake, and drain any connections
    // already queued in the listener's kernel accept queue from the stopped request.
    // Returns an error if the listener queue could not be confirmed empty.
    [[nodiscard]] core::Result<void> release_connection(ipc::VideoServer* server = nullptr) noexcept {
        if (connection_.has_value()) {
            close_active_connection();
        }
        if (waiting_.has_value()) {
            waiting_->close();
            waiting_.reset();
            waiting_state_fd_ = -1;
            waiting_attachment_ = 0;
        }
        if (server != nullptr) {
            if (auto drained = server->drain_queued_connections(); !drained) {
                return drained.error();
            }
        }
        return {};
    }

    [[nodiscard]] bool has_connection() const noexcept {
        return connection_.has_value() && !connection_->closed() && state_fd_ >= 0;
    }

    [[nodiscard]] std::uint64_t generation() const noexcept { return generation_; }
    [[nodiscard]] std::uint64_t active_attachment() const noexcept { return active_attachment_; }
    [[nodiscard]] std::uint64_t waiting_attachment() const noexcept { return waiting_attachment_; }
    [[nodiscard]] std::uint64_t retiring_attachment() const noexcept { return retiring_attachment_; }
    [[nodiscard]] bool has_waiting_connection() const noexcept {
        return waiting_.has_value() && !waiting_->closed() && waiting_state_fd_ >= 0;
    }

    [[nodiscard]] bool has_pending_handshake(const ipc::VideoServer& server) const noexcept {
        return server.has_pending_handshake();
    }

    [[nodiscard]] core::Result<ipc::VideoProducer> borrow() {
        if (!has_connection()) {
            return Error{ErrorCode::transport_closed};
        }
        return connection_->borrow();
    }

    [[nodiscard]] int client_fd() const noexcept {
        return has_connection() ? connection_->native_handle() : -1;
    }

    [[nodiscard]] int state_fd() const noexcept {
        return has_connection() ? state_fd_ : -1;
    }

    [[nodiscard]] const ipc::NegotiatedLimits& limits() const noexcept {
        return connection_->limits();
    }

private:
    void close_active_connection() noexcept {
        connection_->close();
        connection_.reset();
        state_fd_ = -1;
        if (serialized_ && active_was_used_ && active_attachment_ != 0) {
            retiring_attachment_ = active_attachment_;
        }
        active_attachment_ = 0;
        active_was_used_ = false;
        ++generation_;
    }

    void report_error(const char* what, ErrorCode code) const {
        if (on_error_) {
            on_error_(what, code);
        }
    }

    std::optional<ipc::VideoProducer> connection_{};
    int state_fd_{-1};
    std::uint64_t generation_{0};
    bool serialized_{false};
    std::uint64_t next_attachment_{1};
    std::uint64_t active_attachment_{0};
    bool active_was_used_{false};
    std::uint64_t retiring_attachment_{0};
    std::optional<ipc::VideoProducer> waiting_{};
    int waiting_state_fd_{-1};
    std::uint64_t waiting_attachment_{0};
    ErrorReporter on_error_{};
};

// Synchronizes ManagedVideoBroker's serialized attachments with ControlService's
// managed screen grant and retirement state (§4.4). No-op in standalone mode.
inline void sync_managed_video_broker(ManagedVideoBroker& broker,
                                      ipc::ControlService& service,
                                      bool session_running) {
    auto* grants = service.resource_grants();
    if (!grants) return;
    if (!broker.serialized()) broker.set_serialized(true);
    if (const auto retiring = broker.retiring_attachment(); retiring != 0) {
        if (grants->screen_active_attachment() == retiring) {
            service.on_screen_detached(retiring);
        }
    }
    if (const auto svc_retiring = service.screen_retiring_attachment();
        svc_retiring != 0 && broker.has_connection() &&
        broker.active_attachment() == svc_retiring) {
        broker.retire_active();
    }
    if (service.screen_retiring_attachment() == 0 && broker.retiring_attachment() != 0 &&
        grants->screen_active_attachment() != broker.retiring_attachment()) {
        (void)broker.confirm_retired(broker.retiring_attachment());
    }
    const auto attached = broker.active_attachment() ? broker.active_attachment()
                                                     : broker.waiting_attachment();
    if (attached != 0) {
        if (grants->screen_attached() != attached) {
            (void)service.on_screen_attached(attached);
        }
    } else if (const auto prev = grants->screen_attached(); prev != 0) {
        service.on_screen_detached(prev);
    }
    if (session_running && broker.has_connection() && service.try_activate_screen()) {
        broker.mark_active_used();
    }
}

} // namespace aa::wireless_receiver
