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
#include <numbers>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scripted {

using Ms = std::chrono::milliseconds;
using Micros = std::chrono::microseconds;
namespace p = aa::protocol;

// The phone: three tones through the real AAP channels (docs/scripted-phone.md),
// with one credit per role, as on USB. What it does without a credit and after
// each focus state is what the A26 did on USB (docs/audio-handoff.md §§5, 8).
class Voices final {
public:
    using Time = std::chrono::steady_clock::time_point;
    using Receive = std::function<void(std::uint8_t channel, std::vector<std::byte>)>;
    using Say = std::function<void(const std::string& json)>;
    static constexpr std::uint32_t kWindow = 1;
    // What the A26 keeps while it can't send. Older sound is lost in the phone.
    static constexpr Micros kPhoneBuffer{341'000};
    // It sends the next delivery without a credit this long after the last one.
    static constexpr Micros kImpatience{400'000};
    // It repeats a gain that got no answer this often, and then gives up as after
    // `loss`. Whether it repeats the other types too is not known.
    static constexpr Micros kAskAgain{500'000};
    static constexpr int kRepeats = 10;

    // `channels`: media, guidance, system.
    Voices(std::array<std::uint8_t, 3> channels, Say say) : say_(std::move(say)) {
        for (std::size_t i = 0; i < voices_.size(); ++i) voices_[i].channel = channels[i];
    }

    void begin(const Receive& receive) {
        for (const auto& voice : voices_)
            receive(voice.channel, p::encode(p::AvSinkSetup{p::AvSinkCodec::pcm}).value());
        start_ = std::chrono::steady_clock::now();
    }
    // False for a credit that the phone didn't spend, or has back already.
    // `heard`: the receiver has read all that the phone sent before then.
    [[nodiscard]] bool credit(std::size_t role, std::int32_t stream, Time heard = Time::min()) {
        auto& voice = voices_.at(role);
        // A restarted channel is not paid for the one before it. Such a credit
        // may only have crossed the restart on its way.
        if (stream != voice.stream) return stream < voice.stream && heard <= start_ + voice.from;
        if (!voice.outstanding) return false;
        --voice.outstanding;
        return true;
    }
    void focus(std::uint32_t state, bool unsolicited) {
        say_(R"({"event":"audio_focus","state":)" + std::to_string(state) + R"(,"unsolicited":)" +
             (unsolicited ? "true" : "false") + "}");
        // Music follows focus, prompts don't. After `loss` (3) the player gives
        // up, and no gain brings it back until someone presses play.
        focused_ = state == 1 || state == 2 || state == 4 || state == 6;
        if (state == 3) pressed_ = false;
        unanswered_ = 0;
    }
    void step(const Receive& receive, Time at = std::chrono::steady_clock::now()) {
        const auto now = std::chrono::duration_cast<Micros>(at - start_);
        if (unanswered_ && now - asked_ >= kAskAgain) {
            if (unanswered_ <= kRepeats) {
                request(1, receive);
                asked_ = now;
                ++unanswered_;
            } else {
                unanswered_ = 0;
                pressed_ = false;
            }
        }
        for (auto& voice : voices_) speak(voice, now, receive);
    }

    // One command per line (docs/scripted-phone.md).
    void command(std::string_view line, const Receive& receive, Time at = std::chrono::steady_clock::now()) {
        const auto split = line.find(' ');
        const auto name = line.substr(0, split);
        const auto rest = split == std::string_view::npos ? std::string_view{} : line.substr(split + 1);
        const auto now = std::chrono::duration_cast<Micros>(at - start_);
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
            if (ok) ask(static_cast<int>(type - types.begin()) + 1, now, receive);
        } else if (name == "play" && rest.empty()) {
            pressed_ = true;
            if (!focused_) ask(1, now, receive);
        } else if (name == "prompt" && (rest == "guidance" || rest == "system")) {
            auto& voice = voices_[rest == "guidance" ? 1 : 2];
            if (!voice.open) voice.next = now;
        } else if (name == "counts" && rest.empty()) {
            std::string counts = R"({"event":"counts")";
            for (const auto& voice : voices_)
                counts += ",\"" + std::string{voice.name} + R"(":{"sent":)" + std::to_string(voice.sent) +
                          R"(,"lost":)" + std::to_string(voice.lost) + R"(,"outstanding":)" +
                          std::to_string(voice.outstanding) + "}";
            say_(counts + "}");
        } else {
            ok = false;
        }
        say_(ok ? R"({"event":"ok"})" : R"({"event":"error","reason":"bad_command"})");
    }

private:
    struct Voice {
        std::string_view name;
        std::uint32_t rate, channels, frames; // frames of one delivery
        double hertz;
        Micros length, every; // one prompt, and the time from one to the next. 0: no end
        Micros next{}; // when the next prompt or piece of music begins
        bool open{};
        Micros last{}; // when it last sent
        Micros from{}; // when this one began, on the phone's unshifted clock
        std::uint64_t at{}; // frames since then, lost ones included
        std::uint64_t sent{}, lost{};
        std::uint32_t outstanding{};
        std::int32_t stream{};
        std::uint8_t channel{};
    };

    static std::optional<std::int64_t> number(std::string_view text) {
        std::int64_t value{};
        const auto end = text.data() + text.size();
        const auto [stop, error] = std::from_chars(text.data(), end, value);
        if (error != std::errc{} || stop != end || value < -60'000 || value > 60'000) return {};
        return value;
    }

    void ask(int focus, Micros now, const Receive& receive) {
        request(focus, receive);
        asked_ = now;
        unanswered_ = focus == 1 ? 1 : 0;
    }
    static void request(int focus, const Receive& receive) {
        receive(0, {std::byte{0}, std::byte{18}, std::byte{8}, static_cast<std::byte>(focus)});
    }

    static Micros length(const Voice& voice, std::uint64_t frames) {
        return Micros{static_cast<std::int64_t>(frames * 1'000'000 / voice.rate)};
    }

    void speak(Voice& voice, Micros now, const Receive& receive) {
        const bool music = voice.length == Micros{};
        if (now < stalled_) return;
        if (!voice.open) {
            if (now < voice.next || (music && !playing())) return;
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
        if (music && !playing()) return stop();
        // A delivery is sent once all of it was captured and there is a credit,
        // or the phone has waited long enough for one.
        for (;;) {
            const auto captured = voice.from + length(voice, voice.at + voice.frames);
            if (captured > now) return;
            if (now - captured > kPhoneBuffer) {
                voice.at += voice.frames;
                voice.lost += voice.frames;
            } else if (voice.outstanding < kWindow || now - voice.last >= kImpatience) {
                voice.last = now;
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

    [[nodiscard]] bool playing() const { return focused_ && pressed_; }

    Say say_;
    bool focused_{true}, pressed_{true};
    Time start_{};
    int unanswered_{}; // times that it asked for the gain
    Micros asked_{}, stalled_{}, jump_{};
    std::array<Voice, 3> voices_{{
        {"media", 48000, 2, 2048, 500, {}, {}},
        {"guidance", 16000, 1, 1024, 1000, Ms{1920}, Ms{5000}, Ms{1000}},
        {"system", 16000, 1, 1024, 2000, Ms{256}, Ms{3000}, Ms{2000}},
    }};
};

// The managed receiver around it: the phone's channels straight into AudioControl.
class Audio final {
public:
    using Receive = Voices::Receive;
    static constexpr std::uint32_t kWindow = Voices::kWindow;

    explicit Audio(aa::ipc::AudioControl& control) : control_(control) {}

    [[nodiscard]] static std::vector<p::ServiceDescriptor> services() {
        return {{p::ServiceKey{100}, p::ChannelRole::media_audio, p::AudioConfiguration{{{48000, 16, 2}}}},
                {p::ServiceKey{102}, p::ChannelRole::guidance_audio, p::AudioConfiguration{{{16000, 16, 1}}}},
                {p::ServiceKey{103}, p::ChannelRole::system_audio, p::AudioConfiguration{{{16000, 16, 1}}}}};
    }

    // --- The receiver's side ---
    [[nodiscard]] bool register_sinks(aa::app::WiredSession& session) {
        session_ = &session;
        for (std::size_t i = 0; i < kRoles.size(); ++i) {
            const auto role = static_cast<aa::ipc::audio::Byte>(i + 1);
            aa::channels::DeferredAvDelivery delivery{};
            delivery.window = kWindow;
            delivery.submit = [this, role](const p::MessageView& message, aa::channels::AvDeliveryId id)
                -> aa::core::Result<void> {
                const auto& pcm = message.payload;
                const aa::ipc::audio::Bytes bytes{reinterpret_cast<const aa::ipc::audio::Byte*>(pcm.data()),
                                                  pcm.size()};
                if (!control_.deliver(audio_session_, role, message.header.peer_timestamp_us,
                                      bytes, std::chrono::steady_clock::now()))
                    return aa::Error{aa::ErrorCode::protocol_malformed_message};
                taken_.push_back(id);
                return {};
            };
            delivery.invalidate = [this, role](p::ChannelRole, std::uint64_t) {
                control_.stop(audio_session_, role);
            };
            if (!session.register_deferred_av_sink(kRoles[i], std::move(delivery))) return false;
        }
        return true;
    }

    [[nodiscard]] bool focus(std::uint32_t state, bool unsolicited) {
        if (!session_->send_audio_focus({static_cast<p::AudioFocusState>(state), unsolicited})) return false;
        voices_.focus(state, unsolicited);
        return true;
    }

    void phone_focus(std::uint32_t type) {
        control_.phone_focus(audio_session_, type, std::chrono::steady_clock::now());
    }

    void begin(const Receive& receive) {
        voices_.begin(receive);
        audio_session_ = control_.begin_session(std::chrono::steady_clock::now());
    }

    ~Audio() { control_.end_session(audio_session_, std::chrono::steady_clock::now()); }

    // False once the receiver broke a rule that this phone can see.
    [[nodiscard]] bool step(const Receive& receive) {
        for (const auto& id : std::exchange(taken_, {}))
            if (!session_->complete_av_delivery(id, {}) ||
                !voices_.credit(static_cast<std::size_t>(std::find(kRoles.begin(), kRoles.end(), id.role) -
                                                         kRoles.begin()), id.session_id)) return false;
        voices_.step(receive);
        return true;
    }
    void command(std::string_view line, const Receive& receive) { voices_.command(line, receive); }

private:
    static constexpr std::array kRoles{p::ChannelRole::media_audio, p::ChannelRole::guidance_audio,
                                       p::ChannelRole::system_audio};
    aa::ipc::AudioControl& control_;
    aa::app::WiredSession* session_{};
    std::uint64_t audio_session_{};
    std::deque<aa::channels::AvDeliveryId> taken_{}; // not acknowledged yet
    Voices voices_{{100, 102, 103}, [](const std::string& json) { std::cout << json << std::endl; }};
};

} // namespace scripted
