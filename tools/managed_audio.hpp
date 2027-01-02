// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/app/WiredSession.hpp>
#include <aa/ipc/AudioControl.hpp>

#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <utility>

namespace aa::tools {

// Managed mode: joins one phone link to AudioControl, which hands its sound to
// infotainment (docs/audio-handoff.md §§3, 6, 8). No sound output is opened.
// `Control` is AudioControl itself on Wi-Fi. On USB it is the worker's end of
// the relay to it (audio_relay.hpp). Its callbacks only queue here. service()
// writes to the phone.
// Thread: the one that runs the session and the control. Only service() can
// take time: a write to a slow phone re-enters the transport's checkpoint.
template <class Control>
class PhoneAudio final {
public:
    using Clock = std::chrono::steady_clock;
    using Log = std::function<void(const std::string&)>;

    // `window`: credits per role, 1 on USB and 4 on Wi-Fi.
    PhoneAudio(Control& control, std::uint32_t window, Log log)
        : control_(control), window_(window), log_(std::move(log)) {}
    PhoneAudio(const PhoneAudio&) = delete;
    PhoneAudio& operator=(const PhoneAudio&) = delete;

    void poll() { control_.poll(Clock::now()); }

    [[nodiscard]] core::Result<void> register_sinks(app::WiredSession& session) {
        using protocol::ChannelRole;
        const std::pair<ChannelRole, ipc::audio::Byte> roles[]{
            {ChannelRole::media_audio, 1}, {ChannelRole::guidance_audio, 2}, {ChannelRole::system_audio, 3}};
        for (const auto& [channel, role] : roles) {
            channels::DeferredAvDelivery delivery{};
            delivery.window = window_;
            delivery.submit = [this, role](const auto& message, auto id) { return submit(role, message, id); };
            delivery.invalidate = [this, role, &session](auto, auto) { stopped(role, session.state()); };
            if (auto done = session.register_deferred_av_sink(channel, std::move(delivery)); !done) return done;
        }
        return {};
    }

    // For WiredSessionConfig::on_audio_focus: the controller answers, not AA.
    [[nodiscard]] core::Result<void> phone_focus(protocol::AudioFocusRequestType type) {
        begin();
        control_.phone_focus(*link_, static_cast<std::uint32_t>(type), Clock::now());
        return {};
    }

    // Writes what is due to the phone. Only while the session isn't sending.
    [[nodiscard]] core::Result<void> service(app::WiredSession& session) {
        if (!session.authenticated() || session.outbound_in_progress()) return {};
        begin();
        // A write can re-enter the checkpoint, which queues more or ends the link.
        while (!credits_.empty()) {
            const auto id = credits_.front();
            credits_.pop_front();
            // Ignores a delivery from before the channel's last restart.
            if (auto paid = session.complete_av_delivery(id, {}); !paid) return paid;
        }
        if (const auto focus = std::exchange(want_, {})) {
            if (auto sent = session.send_audio_focus(
                    {static_cast<protocol::AudioFocusState>(focus->first), focus->second});
                !sent)
                return sent;
            if (!link_) return {};
            log_("{\"event\":\"audio_focus\",\"state\":" + std::to_string(focus->first) +
                 ",\"unsolicited\":" + (focus->second ? "true" : "false") + "}");
            written_ = focus;
            poll(); // only now may a revoke count on the phone having its `loss`
        }
        return {};
    }

    // The link is gone. Safe to call again.
    void end() {
        if (!link_) return;
        control_.end_session(*link_, Clock::now());
        log_("{\"event\":\"audio_session\",\"state\":\"ended\",\"session\":" + std::to_string(*link_) + "}");
        link_.reset();
        unpaid_.clear();
        credits_.clear();
        want_.reset();
        written_.reset();
    }

    [[nodiscard]] bool active() const noexcept { return link_.has_value(); }
    // The phone waits for a credit.
    [[nodiscard]] bool owes() const noexcept { return !unpaid_.empty() || !credits_.empty(); }
    // poll() is due soon: a link is up, or an old endpoint is still retiring.
    [[nodiscard]] bool pending() const noexcept { return active() || control_.has_endpoint(); }

private:
    using Focus = std::pair<std::uint32_t, bool>;

    // Once per link. The control side can end a session before its link is
    // gone (StopSession). `link_` then stays, so that no second one begins.
    void begin() {
        if (link_) return;
        link_ = control_.begin_session(window_, Clock::now(),
                                       {[this](auto, auto token) { credit(token); },
                                        [this](auto state, auto unsolicited) { return focus({state, unsolicited}); }});
        log_("{\"event\":\"audio_session\",\"state\":\"started\",\"session\":" + std::to_string(*link_) +
             ",\"window\":" + std::to_string(window_) + "}");
    }

    core::Result<void> submit(ipc::audio::Byte role, const protocol::MessageView& message,
                              channels::AvDeliveryId id) {
        begin();
        const auto token = ++last_token_;
        unpaid_.emplace(token, id);
        const auto& pcm = message.payload;
        if (!control_.deliver(*link_, role, token, message.header.peer_timestamp_us,
                              {reinterpret_cast<const ipc::audio::Byte*>(pcm.data()), pcm.size()}, Clock::now())) {
            log_("{\"event\":\"err\",\"detail\":\"audio_delivery\",\"role\":" + std::to_string(role) +
                 ",\"bytes\":" + std::to_string(pcm.size()) + "}");
            return Error{ErrorCode::protocol_malformed_message};
        }
        return {};
    }

    // The phone stopped, started or set up this channel, or its link ended.
    void stopped(ipc::audio::Byte role, session::State state) {
        using enum session::State;
        if (state == reconnecting || state == stopping || state == failed || state == disconnected) end();
        else if (link_) control_.stop(*link_, role, Clock::now());
    }

    void credit(std::uint64_t token) {
        const auto found = unpaid_.find(token);
        if (found == unpaid_.end()) return;
        credits_.push_back(found->second);
        unpaid_.erase(found);
    }

    // True only once the phone was sent exactly this. AudioControl asks again.
    bool focus(Focus asked) {
        const bool written = std::exchange(written_, {}) == asked;
        want_ = written ? std::nullopt : std::optional{asked};
        return written;
    }

    Control& control_;
    std::uint32_t window_;
    Log log_;
    std::optional<std::uint64_t> link_{}; // its AudioControl session
    std::uint64_t last_token_{};
    std::map<std::uint64_t, channels::AvDeliveryId> unpaid_{};
    std::deque<channels::AvDeliveryId> credits_{};
    std::optional<Focus> want_{}, written_{};
};

using ManagedAudio = PhoneAudio<ipc::AudioControl>;

} // namespace aa::tools
