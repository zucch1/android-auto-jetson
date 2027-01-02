// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/app/WiredSession.hpp>
#include <aa/ipc/AudioControl.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <deque>
#include <functional>
#include <iostream>
#include <map>
#include <numbers>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

namespace scripted {

using Ms = std::chrono::milliseconds;
using Micros = std::chrono::microseconds;
namespace p = aa::protocol;

// The sound of the managed scripted phone (docs/scripted-phone.md): three tones
// through the real AAP channels into AudioControl, with one credit per role.
class Audio final {
public:
    using Time = std::chrono::steady_clock::time_point;
    using Receive = std::function<void(std::uint8_t channel, std::vector<std::byte>)>;
    static constexpr std::uint32_t kWindow = 1; // a wired phone
    // What the A26 keeps while it can't send. Older sound is lost in the phone.
    static constexpr Micros kPhoneBuffer{341'000};

    explicit Audio(aa::ipc::AudioControl& control) : control_(control) {}

    [[nodiscard]] static std::vector<p::ServiceDescriptor> services() {
        return {{p::ServiceKey{100}, p::ChannelRole::media_audio, p::AudioConfiguration{{{48000, 16, 2}}}},
                {p::ServiceKey{102}, p::ChannelRole::guidance_audio, p::AudioConfiguration{{{16000, 16, 1}}}},
                {p::ServiceKey{103}, p::ChannelRole::system_audio, p::AudioConfiguration{{{16000, 16, 1}}}}};
    }

    // --- The receiver's side ---
    [[nodiscard]] bool register_sinks(aa::app::WiredSession& session) {
        session_ = &session;
        for (std::size_t i = 0; i < voices_.size(); ++i) {
            const auto role = static_cast<aa::ipc::audio::Byte>(i + 1);
            aa::channels::DeferredAvDelivery delivery{};
            delivery.window = kWindow;
            delivery.submit = [this, role](const p::MessageView& message, aa::channels::AvDeliveryId id)
                -> aa::core::Result<void> {
                const auto token = ++last_token_;
                unpaid_.emplace(token, id);
                const auto& pcm = message.payload;
                const aa::ipc::audio::Bytes bytes{reinterpret_cast<const aa::ipc::audio::Byte*>(pcm.data()),
                                                  pcm.size()};
                if (!control_.deliver(audio_session_, role, token, message.header.peer_timestamp_us,
                                      bytes, std::chrono::steady_clock::now()))
                    return aa::Error{aa::ErrorCode::protocol_malformed_message};
                return {};
            };
            delivery.invalidate = [this, role](p::ChannelRole, std::uint64_t) {
                control_.stop(audio_session_, role, std::chrono::steady_clock::now());
            };
            if (!session.register_deferred_av_sink(voices_[i].role, std::move(delivery))) return false;
        }
        return true;
    }

    // AudioControl may not be called back from inside, so a credit waits for
    // step(). Each token is paid once: a second or unknown one is a bug here.
    void credit(std::uint64_t token) {
        const auto found = unpaid_.find(token);
        if (found == unpaid_.end()) {
            broken_ = true;
            return;
        }
        paid_.push_back(found->second);
        unpaid_.erase(found);
    }

    [[nodiscard]] bool focus(std::uint32_t state, bool unsolicited) {
        if (!session_->send_audio_focus({static_cast<p::AudioFocusState>(state), unsolicited})) return false;
        std::cout << R"({"event":"audio_focus","state":)" << state << R"(,"unsolicited":)"
                  << (unsolicited ? "true" : "false") << "}" << std::endl;
        // This script's choice, like a player that pauses: music follows focus,
        // prompts don't. It says nothing about what a real phone does.
        playing_ = state == 1 || state == 2 || state == 4 || state == 6;
        return true;
    }

    void phone_focus(std::uint32_t type) {
        control_.phone_focus(audio_session_, type, std::chrono::steady_clock::now());
    }

    void begin(const Receive& receive) {
        for (const auto& voice : voices_)
            receive(voice.channel, p::encode(p::AvSinkSetup{p::AvSinkCodec::pcm}).value());
        start_ = std::chrono::steady_clock::now();
        audio_session_ = control_.begin_session(kWindow, start_);
    }

    ~Audio() { control_.end_session(audio_session_, std::chrono::steady_clock::now()); }

    // --- The phone's side ---
    // False once the receiver broke a rule that this phone can see.
    [[nodiscard]] bool step(const Receive& receive) {
        for (const auto& id : std::exchange(paid_, {})) {
            if (!session_->complete_av_delivery(id, {})) return false;
            auto& voice = voices_[id.role == p::ChannelRole::media_audio ? 0
                                  : id.role == p::ChannelRole::guidance_audio ? 1 : 2];
            // A restarted channel is not paid for the one before it.
            if (id.session_id == voice.stream && voice.outstanding) --voice.outstanding;
        }
        const auto now = std::chrono::duration_cast<Micros>(std::chrono::steady_clock::now() - start_);
        for (auto& voice : voices_) speak(voice, now, receive);
        return !broken_;
    }

    // One command per line (docs/scripted-phone.md).
    void command(std::string_view line, const Receive& receive) {
        const auto split = line.find(' ');
        const auto name = line.substr(0, split);
        const auto rest = split == std::string_view::npos ? std::string_view{} : line.substr(split + 1);
        const auto now = std::chrono::duration_cast<Micros>(std::chrono::steady_clock::now() - start_);
        const auto value = number(rest);
        bool ok = true;
        if (name == "stall" && value && *value > 0) {
            stalled_ = now + Ms{*value};
        } else if (name == "jump" && value && *value) {
            jump_ += Ms{*value};
        } else if (name == "focus") {
            constexpr std::array<std::string_view, 4> types{"gain", "transient", "duck", "release"};
            const auto type = std::find(types.begin(), types.end(), rest);
            ok = type != types.end();
            if (ok)
                receive(0, {std::byte{0}, std::byte{18}, std::byte{8},
                            static_cast<std::byte>(type - types.begin() + 1)});
        } else if (name == "prompt" && (rest == "guidance" || rest == "system")) {
            auto& voice = voices_[rest == "guidance" ? 1 : 2];
            if (!voice.open) voice.next = now;
        } else if (name == "counts" && rest.empty()) {
            std::cout << R"({"event":"counts")";
            for (const auto& voice : voices_)
                std::cout << ",\"" << voice.name << R"(":{"sent":)" << voice.sent << R"(,"lost":)"
                          << voice.lost << R"(,"outstanding":)" << voice.outstanding << "}";
            std::cout << "}" << std::endl;
        } else {
            ok = false;
        }
        std::cout << (ok ? R"({"event":"ok"})" : R"({"event":"error","reason":"bad_command"})") << std::endl;
    }

private:
    struct Voice {
        std::string_view name;
        p::ChannelRole role;
        std::uint8_t channel;
        std::uint32_t rate, channels, frames; // frames of one delivery
        double hertz;
        Micros length, every; // one prompt, and the time from one to the next. 0: no end
        Micros next{}; // when the next prompt or piece of music begins
        bool open{};
        Micros from{}; // when this one began, on the phone's unshifted clock
        std::uint64_t at{}; // frames since then, lost ones included
        std::uint64_t sent{}, lost{};
        std::uint32_t outstanding{};
        std::int32_t stream{};
    };

    static std::optional<std::int64_t> number(std::string_view text) {
        std::int64_t value{};
        const auto end = text.data() + text.size();
        const auto [stop, error] = std::from_chars(text.data(), end, value);
        if (error != std::errc{} || stop != end || value < -60'000 || value > 60'000) return {};
        return value;
    }

    static Micros length(const Voice& voice, std::uint64_t frames) {
        return Micros{static_cast<std::int64_t>(frames * 1'000'000 / voice.rate)};
    }

    void speak(Voice& voice, Micros now, const Receive& receive) {
        const bool music = voice.length == Micros{};
        if (now < stalled_) return;
        if (!voice.open) {
            if (now < voice.next || (music && !playing_)) return;
            receive(voice.channel, p::encode(p::AvSinkStart{++voice.stream, 0}).value());
            voice.open = true;
            voice.from = now;
            voice.at = 0;
            voice.outstanding = 0;
        }
        const auto stop = [&] {
            receive(voice.channel, p::encode(p::AvSinkStop{}).value());
            voice.open = false;
            voice.next = std::max(now, voice.from + voice.every);
        };
        if (music && !playing_) return stop();
        // A delivery is sent once all of it was captured and there is a credit.
        for (;;) {
            const auto captured = voice.from + length(voice, voice.at + voice.frames);
            if (captured > now) return;
            if (now - captured > kPhoneBuffer) {
                voice.at += voice.frames;
                voice.lost += voice.frames;
            } else if (voice.outstanding < kWindow) {
                send(voice, receive);
            } else {
                return;
            }
            if (!music && length(voice, voice.at) >= voice.length) return stop();
        }
    }

    void send(Voice& voice, const Receive& receive) {
        std::vector<std::byte> message(2); // id 0: media with a timestamp
        // One hour ahead, so that no jump maps below 0.
        const auto stamp = static_cast<std::uint64_t>(
            (Micros{std::chrono::hours{1}} + voice.from + length(voice, voice.at) + jump_).count());
        for (int shift = 56; shift >= 0; shift -= 8)
            message.push_back(static_cast<std::byte>((stamp >> shift) & 255));
        for (std::uint32_t i = 0; i < voice.frames; ++i) {
            const auto angle = 2 * std::numbers::pi * voice.hertz *
                               static_cast<double>((voice.at + i) % voice.rate) / voice.rate;
            const auto sample = static_cast<std::uint16_t>(static_cast<std::int16_t>(6000 * std::sin(angle)));
            for (std::uint32_t channel = 0; channel < voice.channels; ++channel) {
                message.push_back(static_cast<std::byte>(sample & 255));
                message.push_back(static_cast<std::byte>(sample >> 8));
            }
        }
        ++voice.outstanding;
        voice.sent += voice.frames;
        voice.at += voice.frames;
        receive(voice.channel, std::move(message));
    }

    aa::ipc::AudioControl& control_;
    aa::app::WiredSession* session_{};
    std::uint64_t audio_session_{}, last_token_{};
    std::map<std::uint64_t, aa::channels::AvDeliveryId> unpaid_{};
    std::deque<aa::channels::AvDeliveryId> paid_{};
    bool broken_{}, playing_{true};
    Time start_{};
    Micros stalled_{}, jump_{};
    std::array<Voice, 3> voices_{{
        {"media", p::ChannelRole::media_audio, 100, 48000, 2, 2048, 500, {}, {}},
        {"guidance", p::ChannelRole::guidance_audio, 102, 16000, 1, 1024, 1000, Ms{1920}, Ms{5000}, Ms{1000}},
        {"system", p::ChannelRole::system_audio, 103, 16000, 1, 1024, 2000, Ms{256}, Ms{3000}, Ms{2000}},
    }};
};

} // namespace scripted
