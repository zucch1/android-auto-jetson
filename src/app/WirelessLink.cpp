// SPDX-License-Identifier: GPL-3.0-or-later
#include <aa/app/WirelessLink.hpp>
#include <aa/protocol/WifiProjection.hpp>
#include <aa/transport/TlsTransport.hpp>
#include <arpa/inet.h>

namespace aa::app {
using namespace std::chrono_literals;
WirelessLink::WirelessLink(WiredSessionDeps deps, Config config) : deps_(deps), config_(std::move(config)) {}
WirelessLink::~WirelessLink() { stop(); }
bool WirelessLink::listening() const { return listener_ != nullptr; }
core::Result<void> WirelessLink::listen(const helper::ApSnapshot& snapshot) {
    in_addr address{};
    if (::inet_pton(AF_INET, snapshot.ip.c_str(), &address) != 1 || address.s_addr == INADDR_ANY ||
        IN_MULTICAST(ntohl(address.s_addr)) || snapshot.port < 1024 || snapshot.port > 65535 || !snapshot.generation)
        return Error{ErrorCode::invalid_argument};
    close_admission();
    auto listener = transport::TcpListener::listen(snapshot.ip.c_str(), static_cast<std::uint16_t>(snapshot.port));
    if (!listener) return listener.error();
    bssid_ = snapshot.bssid; generation_ = snapshot.generation;
    listener_ = std::move(listener).value();
    return {};
}
void WirelessLink::close_admission() {
    if (listener_) listener_->close();
    listener_.reset();
}
void WirelessLink::goodbye() {
    close_admission();
    // Any input or hangup ends the grace period. Nothing from the peer is
    // dispatched or counted as proof after admission closes.
    // A send can re-enter checkpoint even before the first socket write.
    // Do not pump credential observation during retirement.
    if (session_ && transport_ && session_->send_wireless_goodbye())
        transport_->wait_for_peer_activity(100ms);
    if (session_) session_->request_stop();
}
void WirelessLink::stop() {
    close_admission();
    if (session_) {
        session_->request_stop(); session_->tick();
        if (session_->state() == session::State::stopping) (void)session_->apply(session::Event::cleanup_finished);
    }
    if (transport_) { transport_->set_io_checkpoint({}); transport_->close(); }
    session_.reset(); transport_.reset(); coordinator_ = nullptr;
}
void WirelessLink::set_io_checkpoint_interval(std::chrono::milliseconds interval) noexcept {
    io_checkpoint_interval_ = std::max(std::chrono::milliseconds{1}, interval);
    if (transport_) transport_->set_io_checkpoint_interval(io_checkpoint_interval_);
}
std::optional<WiredSession::RejectedFrame> WirelessLink::last_reject() const {
    return session_ ? session_->last_reject() : last_reject_;
}
std::optional<diagnostics::QueueRejection> WirelessLink::last_queue_rejection() const {
    return session_ ? session_->last_queue_rejection() : last_queue_rejection_;
}
void WirelessLink::capture_session_errors() {
    if (!session_) return;
    last_reject_ = session_->last_reject();
    last_queue_rejection_ = session_->last_queue_rejection();
}
core::Result<void> WirelessLink::attach(std::unique_ptr<transport::TcpTransport> tcp,
                                       const trust::PhoneIdentity& phone) {
    last_reject_.reset();
    last_queue_rejection_.reset();
    auto config = config_.session;
    // The AP snapshot can survive a reconnect. Give each TCP session its own ID.
    config.session.value += sessions_started_++;
    config.lifecycle.link = session::LinkKind::wireless;
    config.lifecycle.phases.negotiate = core::Milliseconds{10'000};
    session_ = std::make_unique<WiredSession>(deps_, config);
    auto services = config_.services;
    if (config_.video_offer) {
        auto profiles = config_.video_offer();
        if (profiles.empty()) return Error{ErrorCode::channel_caps_unsupported};
        for (auto& descriptor : services) {
            if (auto* video = std::get_if<protocol::VideoConfiguration>(&descriptor.configuration)) {
                video->profiles = std::move(profiles);
                break;
            }
        }
    }
    for (const auto& descriptor : services)
        if (descriptor.role == protocol::ChannelRole::wifi_projection) return Error{ErrorCode::invalid_argument};
    services.push_back({config_.wifi_service, protocol::ChannelRole::wifi_projection,
                       protocol::WifiProjectionConfiguration{bssid_}});
    if (auto configured = session_->configure(std::move(services)); !configured) return configured.error();
    for (const auto& [role, sink] : config_.sinks) {
        if (!sink) return Error{ErrorCode::invalid_argument};
        if (auto registered = session_->register_sink(role, *sink); !registered) return registered.error();
    }
    if (auto registered = session_->register_sink(protocol::ChannelRole::wifi_projection, *this); !registered)
        return registered.error();
    transport_ = std::move(tcp);
    session_->attach_transport(transport_.get());
    auto cipher = transport::make_client_handshake_cipher([this, phone] {
        return coordinator_ && coordinator_->valid_session() &&
            (session_->authenticated() || coordinator_->admitting()) &&
            deps_.trust.lookup(phone) == trust::Decision::approved;
    });
    if (!cipher) return Error{ErrorCode::transport_unauthorized_peer};
    session_->attach_cipher(std::move(cipher));
    if (auto result = session_->apply(session::Event::start_discovery); !result) return result.error();
    if (auto result = session_->phone_discovered(phone); !result) return result.error();
    if (auto result = session_->apply(session::Event::transport_ready); !result) return result.error();
    auth_until_ = std::chrono::steady_clock::now() + 9950ms;
    return {};
}
void WirelessLink::checkpoint(HandoffEligibilityCoordinator& coordinator, const std::function<void()>& work) {
    if (session_ && session_->sending_goodbye()) return;
    if (work) work();
    const bool active = session_ && (session_->state() == session::State::active || session_->state() == session::State::degraded);
    coordinator.tick(active);
    if (!session_) return;
    if (!coordinator.valid_session() || (!session_->authenticated() && std::chrono::steady_clock::now() >= auth_until_))
        session_->request_stop();
    if (session_->state() == session::State::active && !coordinator.admitting())
        (void)session_->apply(session::Event::degrade);
}
core::Result<bool> WirelessLink::poll(HandoffEligibilityCoordinator& coordinator, std::function<void()> work) {
    using Retirement = HandoffEligibilityCoordinator::Retirement;
    last_reject_.reset();
    last_queue_rejection_.reset();
    coordinator_ = &coordinator;
    checkpoint(coordinator, work);
    if (session_ && session_->failure()) {
        capture_session_errors();
        const auto error = *session_->failure();
        stop(); coordinator.retire(Retirement::respect_backoff); return error;
    }
    if (!session_) {
        if (!listener_ || !coordinator.admitting()) return false;
        // The checkpoint can retire admission, but cannot destroy the listener
        // whose accept is on-stack. Retirement is applied after accept returns.
        auto listener = std::move(listener_);
        core::CancellationSource cancel;
        auto tcp = listener->accept({std::chrono::steady_clock::now() + 25ms, cancel.get_token()}, [&] {
            checkpoint(coordinator, work);
            if (!coordinator.admitting()) cancel.request_stop();
        });
        if (coordinator.admitting()) listener_ = std::move(listener);
        if (!tcp) {
            if (tcp.error().code() == ErrorCode::timeout || tcp.error().code() == ErrorCode::cancelled) return false;
            return tcp.error();
        }
        // Binding (docs/wireless-handoff.md): the listener belongs to the validated
        // activation, whose PSK the helper released only to phone(); the helper
        // firewall admits this port only from that activation's stations.
        const auto phone = coordinator.phone();
        if (!phone || !coordinator.admitting() || coordinator.snapshot_generation() != generation_)
            return Error{ErrorCode::transport_unauthorized_peer};
        if (auto attached = attach(std::move(tcp).value(), *phone); !attached) {
            capture_session_errors(); stop(); coordinator.retire(Retirement::respect_backoff); return attached.error();
        }
        close_admission();
        transport_->set_io_checkpoint([this, &coordinator, work] { checkpoint(coordinator, work); });
        transport_->set_io_checkpoint_interval(io_checkpoint_interval_);
        if (auto sent = session_->send_version_request(1, 6); !sent) {
            capture_session_errors(); stop(); coordinator.retire(Retirement::respect_backoff); return sent.error();
        }
        return true;
    }
    auto result = session_->poll_transport();
    session_->tick();
    if (!result || session_->failure() || session_->token().stop_requested() || !coordinator.valid_session()) {
        capture_session_errors();
        const auto error = session_->failure() ? *session_->failure()
                           : (result ? Error{ErrorCode::cancelled} : result.error());
        stop(); coordinator.retire(Retirement::respect_backoff); return error;
    }
    if (session_->authenticated() && session_->channel_opens() && session_->state() == session::State::negotiating) {
        if (coordinator.bootstrap_completed()) (void)session_->apply(session::Event::negotiation_succeeded);
        else coordinator.confirm_completion();
    }
    return result;
}
core::Result<void> WirelessLink::on_message(const protocol::MessageView& message) {
    if (!coordinator_ || !coordinator_->admitting()) return Error{ErrorCode::transport_unauthorized_peer};
    auto request = protocol::decode_wifi_credentials_request(message);
    if (!request) return request.error();
    auto payload = protocol::encode(protocol::WifiCredentialsResponse{
        protocol::WifiSecurityMode::wpa2_personal, {static_cast<std::int32_t>(config_.ap_channel)},
        protocol::WifiAccessPointType::dynamic});
    if (!payload) return payload.error();
    return session_->send_channel_payload(protocol::ChannelRole::wifi_projection, std::move(payload).value());
}
}
