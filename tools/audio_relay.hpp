// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/ipc/AudioControl.hpp>
#include <aa/ipc/SharedFd.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <sys/socket.h>
#include <utility>
#include <vector>

namespace aa::tools {

// Managed USB sound between the worker, which has the phone, and the one
// AudioControl in the supervisor (docs/audio-handoff.md §2.3, §6.2). A private
// SOCK_SEQPACKET pair: both ends are this build, so it has no version. Neither
// end ever blocks, and what the socket refuses waits in order in its sender.
struct AudioRelayHeader final {
    enum Kind : std::uint32_t {
        // worker -> supervisor
        begin = 1,     // value: credit window
        deliver,       // role, token, phone_us, arrival_ns, then the PCM
        stop,          // role
        request_focus, // value: the phone's request
        focus_written, // token: the answer that reached the phone
        end,
        // supervisor -> worker
        credit, // role, token
        focus,  // token, value: state, role: 1 when unsolicited
        refuse, // the phone broke a limit: its session is over
    };
    std::uint32_t kind{}, role{}, value{}, reserved{};
    std::uint64_t link{}; // the phone link it belongs to
    std::uint64_t token{}, phone_us{};
    std::int64_t arrival_ns{};
};
static_assert(sizeof(AudioRelayHeader) == 48);

class AudioRelaySocket final {
public:
    // The largest delivery: 4800 stereo frames. Larger ones never leave the worker.
    static constexpr std::size_t kMaxPcm = std::size_t{ipc::audio::largest(1)} * 4;
    struct Message {
        AudioRelayHeader header{};
        ipc::audio::Bytes pcm{}; // valid until the next read()
    };

    void adopt(ipc::SharedFd fd) {
        fd_ = std::move(fd);
        waiting_.clear();
        const int size = 256 * 1024; // about ten large deliveries
        (void)::setsockopt(fd_.get(), SOL_SOCKET, SO_SNDBUF, &size, sizeof size);
    }
    void close() {
        fd_ = {};
        waiting_.clear();
    }
    [[nodiscard]] int fd() const noexcept { return fd_.get(); }
    [[nodiscard]] std::size_t waiting() const noexcept { return waiting_.size(); }

    void put(const AudioRelayHeader& header, ipc::audio::Bytes pcm = {}) {
        if (fd() < 0) return;
        flush();
        if (waiting_.empty() && send(header, pcm)) return;
        waiting_.push_back({header, {pcm.begin(), pcm.end()}});
    }
    void flush() {
        while (!waiting_.empty() && send(waiting_.front().first, waiting_.front().second)) waiting_.pop_front();
    }
    // Only the newest focus answer matters.
    void drop_waiting(AudioRelayHeader::Kind kind) {
        std::erase_if(waiting_, [&](const auto& entry) { return entry.first.kind == kind; });
    }

    // The next message. Without one the socket is empty, or closed by the peer.
    [[nodiscard]] std::optional<Message> read() {
        while (fd() >= 0) {
            const auto size = ::recv(fd(), buffer_.data(), buffer_.size(), MSG_DONTWAIT | MSG_TRUNC);
            // A peer that closed with our messages unread says ECONNRESET once,
            // ahead of its own last ones.
            if (size < 0 && (errno == EINTR || errno == ECONNRESET)) continue;
            if (size < 0 && errno == EAGAIN) return {};
            const auto length = static_cast<std::size_t>(std::max<ssize_t>(size, 0));
            Message message;
            if (length >= sizeof message.header) std::memcpy(&message.header, buffer_.data(), sizeof message.header);
            // Only a delivery has more than a header. Anything else is no message of ours.
            if (length < sizeof message.header || length > buffer_.size() ||
                (length > sizeof message.header) != (message.header.kind == AudioRelayHeader::deliver)) {
                close();
                return {};
            }
            message.pcm = ipc::audio::Bytes{buffer_}.subspan(sizeof message.header, length - sizeof message.header);
            return message;
        }
        return {};
    }

private:
    // False when it has to wait. A peer that is gone is seen by read().
    bool send(const AudioRelayHeader& header, ipc::audio::Bytes pcm) {
        std::array<iovec, 2> parts{{{const_cast<AudioRelayHeader*>(&header), sizeof header},
                                    {const_cast<ipc::audio::Byte*>(pcm.data()), pcm.size()}}};
        msghdr message{};
        message.msg_iov = parts.data();
        message.msg_iovlen = pcm.empty() ? 1 : 2;
        ssize_t sent;
        do {
            sent = ::sendmsg(fd(), &message, MSG_DONTWAIT | MSG_NOSIGNAL);
        } while (sent < 0 && errno == EINTR);
        return sent >= 0 || (errno != EAGAIN && errno != ENOBUFS);
    }

    ipc::SharedFd fd_{};
    std::deque<std::pair<AudioRelayHeader, std::vector<ipc::audio::Byte>>> waiting_{};
    std::array<ipc::audio::Byte, sizeof(AudioRelayHeader) + kMaxPcm> buffer_{};
};

// The worker's end, used by PhoneAudio as if it were AudioControl.
// Thread: the session thread, after adopt().
class AudioRelayClient final {
public:
    using Time = ipc::AudioControl::Time;
    // Messages kept here while the supervisor doesn't read. A phone that keeps
    // its one credit per role sends a few. More ends its session.
    static constexpr std::size_t kMaxWaiting = 64;

    void adopt(ipc::SharedFd fd) { socket_.adopt(std::move(fd)); }
    [[nodiscard]] bool connected() const noexcept { return socket_.fd() >= 0; }
    // Why the phone session must end: the supervisor refused the phone's sound,
    // or there is no supervisor any more.
    [[nodiscard]] std::optional<ErrorCode> failure() const noexcept {
        if (refused_) return ErrorCode::protocol_malformed_message;
        return connected() ? std::nullopt : std::optional{ErrorCode::transport_closed};
    }

    std::uint64_t begin_session(std::uint32_t window, Time, ipc::AudioPhone phone) {
        phone_ = std::move(phone);
        put({.kind = AudioRelayHeader::begin, .value = window, .link = ++link_});
        return link_;
    }
    void end_session(std::uint64_t link, Time) {
        put({.kind = AudioRelayHeader::end, .link = link});
        phone_ = {};
        sent_.clear();
        focus_.reset();
    }
    [[nodiscard]] bool deliver(std::uint64_t link, ipc::audio::Byte role, std::uint64_t token,
                               std::uint64_t phone_us, ipc::audio::Bytes pcm, Time now) {
        if (failure() || pcm.empty() || pcm.size() > AudioRelaySocket::kMaxPcm) return false;
        sent_.emplace(token, now);
        put({.kind = AudioRelayHeader::deliver, .role = role, .link = link, .token = token, .phone_us = phone_us,
             .arrival_ns = now.time_since_epoch().count()}, pcm);
        return !failure();
    }
    void stop(std::uint64_t link, ipc::audio::Byte role, Time) {
        put({.kind = AudioRelayHeader::stop, .role = role, .link = link});
    }
    void phone_focus(std::uint64_t link, std::uint32_t type, Time) {
        put({.kind = AudioRelayHeader::request_focus, .value = type, .link = link});
    }

    void poll(Time now) {
        socket_.flush();
        while (const auto message = socket_.read()) {
            const auto& in = message->header;
            if (in.link != link_ || !phone_.credit) continue; // for a link that is gone
            if (in.kind == AudioRelayHeader::refuse) refused_ = true;
            if (in.kind == AudioRelayHeader::focus) focus_ = in;
            if (in.kind != AudioRelayHeader::credit) continue;
            const auto sent = sent_.find(in.token);
            if (sent == sent_.end()) continue;
            count(now - sent->second);
            sent_.erase(sent);
            phone_.credit(static_cast<ipc::audio::Byte>(in.role), in.token);
        }
        // Asked until it reached the phone. Only then may the supervisor count on it.
        if (focus_ && phone_.focus(focus_->value, focus_->role != 0)) {
            put({.kind = AudioRelayHeader::focus_written, .link = link_, .token = focus_->token});
            focus_.reset();
        }
    }

    // How long a credit took from the delivery to its return, without the write
    // to the phone. The percentile is the upper edge of a 250 us step.
    [[nodiscard]] std::string turnaround_json() const {
        std::uint64_t seen = 0;
        std::size_t step = 0;
        while (step + 1 < steps_.size() && (seen += steps_[step]) * 100 < credits_ * 99) ++step;
        return "{\"event\":\"audio_relay\",\"credits\":" + std::to_string(credits_) +
               ",\"p99_us\":" + std::to_string(credits_ ? (step + 1) * 250 : 0) +
               ",\"worst_us\":" + std::to_string(worst_.count()) +
               ",\"most_waiting\":" + std::to_string(most_waiting_) + "}";
    }

private:
    void put(const AudioRelayHeader& header, ipc::audio::Bytes pcm = {}) {
        if (socket_.waiting() >= kMaxWaiting) {
            refused_ = true;
            return;
        }
        socket_.put(header, pcm);
        most_waiting_ = std::max(most_waiting_, socket_.waiting());
    }
    void count(Time::duration took) {
        const auto us = std::chrono::duration_cast<std::chrono::microseconds>(took);
        ++credits_;
        ++steps_[std::min(static_cast<std::size_t>(us.count() / 250), steps_.size() - 1)];
        worst_ = std::max(worst_, us);
    }

    AudioRelaySocket socket_{};
    ipc::AudioPhone phone_{};
    std::uint64_t link_{};
    std::map<std::uint64_t, Time> sent_{};
    std::optional<AudioRelayHeader> focus_{};
    bool refused_{};
    std::uint64_t credits_{};
    std::size_t most_waiting_{};
    std::chrono::microseconds worst_{};
    std::array<std::uint32_t, 400> steps_{}; // up to 100 ms
};

// The supervisor's end: one worker's phone link on the one AudioControl.
// Thread: the ControlService thread.
class AudioRelay final {
public:
    using Clock = std::chrono::steady_clock;
    static constexpr int kMessagesPerTurn = 64;
    // Messages kept here while the worker doesn't read. All the credits that can
    // come due at once fit, with the window of 1: each role's waiting deliveries
    // and the one it is owed, then a focus answer and a refusal. With more the
    // worker is stuck: the relay closes, and it ends when it reads that.
    static constexpr std::size_t kMaxWaiting = 256;
    static_assert(3 * (ipc::AudioControl::kMaxWaiting + 1) + 2 <= kMaxWaiting);

    explicit AudioRelay(ipc::AudioControl& control) : control_(control) {}
    AudioRelay(const AudioRelay&) = delete;
    AudioRelay& operator=(const AudioRelay&) = delete;

    // For a new worker: its end, or none.
    [[nodiscard]] ipc::SharedFd open() {
        finish();
        int pair[2];
        if (::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair) != 0) return {};
        socket_.adopt(ipc::SharedFd{pair[0]});
        return ipc::SharedFd{pair[1]};
    }
    // Readable when poll() has something to do.
    [[nodiscard]] int descriptor() const noexcept { return socket_.fd(); }

    void poll(int limit = kMessagesPerTurn) {
        if (socket_.fd() < 0) return;
        socket_.flush();
        if (stuck_) return finish();
        while (limit-- > 0) {
            const auto message = socket_.read();
            if (!message) break;
            take(*message);
        }
        if (socket_.fd() < 0) settle(); // its worker is gone
    }

    // The worker is dead or stuck, and can't send any more. What it handed over
    // counts first, and only then does its phone session end.
    void finish() {
        if (socket_.fd() >= 0) (void)::shutdown(socket_.fd(), SHUT_RD);
        while (const auto message = socket_.read()) take(*message);
        settle();
        socket_.close();
        stuck_ = false;
    }

private:
    // Also from AudioControl's callbacks, so only poll() closes.
    void put(const AudioRelayHeader& header) {
        if (socket_.waiting() >= kMaxWaiting) stuck_ = true;
        else socket_.put(header);
    }
    void settle() {
        if (session_) control_.end_session(session_, Clock::now());
        session_ = 0;
        asked_.reset();
    }

    void take(const AudioRelaySocket::Message& message) {
        const auto& in = message.header;
        const auto now = Clock::now();
        const auto role = static_cast<ipc::audio::Byte>(in.role);
        // Sound of a link that is over still counts, as `ungranted`.
        const auto session = in.link == link_ ? session_ : 0;
        switch (in.kind) {
        case AudioRelayHeader::begin:
            link_ = in.link;
            asked_.reset();
            session_ = control_.begin_session(in.value, now, {
                [this](auto to, auto token) {
                    put({.kind = AudioRelayHeader::credit, .role = to, .link = link_, .token = token});
                },
                [this](auto state, auto unsolicited) { return focus(state, unsolicited); }});
            break;
        case AudioRelayHeader::deliver:
            if (control_.deliver(session, role, in.token, in.phone_us, message.pcm, now,
                                 Clock::time_point{Clock::duration{in.arrival_ns}})) break;
            if (!session) break; // refused already
            put({.kind = AudioRelayHeader::refuse, .link = in.link});
            settle();
            break;
        case AudioRelayHeader::stop: control_.stop(session, role, now); break;
        case AudioRelayHeader::request_focus: control_.phone_focus(session, in.value, now); break;
        case AudioRelayHeader::focus_written:
            if (session && asked_ && in.token == asked_->token) {
                written_ = true;
                control_.poll(now); // takes the answer before the phone's next request
            }
            break;
        case AudioRelayHeader::end:
            if (session) settle();
            break;
        default: break;
        }
    }

    // True once the worker said that it wrote exactly this. AudioControl asks again.
    bool focus(std::uint32_t state, bool unsolicited) {
        const std::uint32_t own = unsolicited ? 1 : 0;
        if (!asked_ || asked_->value != state || asked_->role != own) {
            asked_ = {.kind = AudioRelayHeader::focus, .role = own, .value = state, .link = link_, .token = ++answers_};
            written_ = false;
            socket_.drop_waiting(AudioRelayHeader::focus);
            put(*asked_);
        }
        if (!written_) return false;
        asked_.reset();
        return true;
    }

    ipc::AudioControl& control_;
    AudioRelaySocket socket_{};
    std::uint64_t link_{}, session_{}; // the worker's number, and AudioControl's
    std::uint64_t answers_{};
    std::optional<AudioRelayHeader> asked_{};
    bool written_{}, stuck_{};
};

} // namespace aa::tools
