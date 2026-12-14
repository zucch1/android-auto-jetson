// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/protocol/Protocol.hpp>
#include <array>
#include <cerrno>
#include <deque>
#include <algorithm>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

namespace managed {
namespace p = aa::protocol;
using Id = std::uint64_t;
using Bytes = std::vector<std::byte>;
constexpr std::array roles{p::ChannelRole::media_audio, p::ChannelRole::guidance_audio,
                           p::ChannelRole::system_audio};

struct Totals {
    Id submitted{}, sent{}, cancelled{}, unsent_records{};
    // At most one delivery is pending, so cancellation is one contiguous suffix.
    Id cancelled_role{}, cancelled_epoch{}, cancelled_delivery{}, cancelled_first{};
};

// Single owner thread. The fixture admits one complete delivery at a time,
// with space for its start/reset and three terminal records. A blocked
// consumer must drain and pump before the replay driver can advance.
class Playback final : public p::MessageSink {
    enum Kind : unsigned { start = 1, pcm, discontinuity, end };
    struct Stream {
        Id epoch{}, next{}, last_time{}, last_valid_time{}, delivery{};
    };
    struct Packet {
        Bytes bytes;
        Id frames;
        unsigned index;
        Kind kind;
        Stream after;
    };
    // Only successful sends commit these cursors. IDs, in contrast, are
    // reserved at admission so cancelled ranges can never be reused.
    std::array<Stream, 3> streams_{};
    std::deque<Packet> queue_;
    Id epoch_{}, delivery_{};
    int fd_{-1};
    unsigned block_{};
    Totals totals_{};

    static void put(Bytes& bytes, Id value, unsigned width) {
        for (unsigned i = 0; i < width; ++i) {
            bytes.push_back(static_cast<std::byte>(value & 255));
            value >>= 8;
        }
    }

    void record(unsigned index, Stream& stream, Kind kind, std::span<const std::byte> samples = {}) {
        const unsigned channels = index == 0 ? 2 : 1;
        const auto frames = samples.size() / (2 * channels);
        Bytes bytes;
        bytes.reserve(48 + samples.size());
        put(bytes, 1, 1);
        put(bytes, kind, 1);
        put(bytes, index + 1, 1);
        put(bytes, stream.last_time != 0, 1);
        put(bytes, index == 0 ? 48000 : 16000, 4);
        put(bytes, channels, 4);
        put(bytes, frames, 4);
        put(bytes, stream.epoch, 8);
        put(bytes, stream.delivery, 8);
        put(bytes, stream.next, 8);
        put(bytes, stream.last_time, 8);
        bytes.insert(bytes.end(), samples.begin(), samples.end());
        stream.next += frames;
        // A discontinuity closes the old epoch even if its successor's
        // START stalls. No END is due until that START has been sent.
        const auto after = kind == end || kind == discontinuity ? Stream{} : stream;
        queue_.push_back({std::move(bytes), frames, index, kind, after});
    }

public:
    ~Playback() override { close_streams(); }
    [[nodiscard]] bool active() const { return fd_ >= 0; }
    [[nodiscard]] bool ready() const { return active() && queue_.empty(); }
    [[nodiscard]] Totals totals() const { return totals_; }

    void begin_grant() { totals_ = {}; }

    int open(unsigned block) {
        int pair[2];
        if (active() || block < 64 || block > 8192 || block % 4 ||
            socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, pair))
            return -1;
        fd_ = pair[0];
        block_ = block;
        return pair[1];
    }

    bool pump() {
        while (!queue_.empty()) {
            const auto& packet = queue_.front();
            const auto n = send(fd_, packet.bytes.data(), packet.bytes.size(), MSG_NOSIGNAL);
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return true;
            if (n != static_cast<ssize_t>(packet.bytes.size())) return false;
            streams_[packet.index] = packet.after;
            totals_.sent += packet.frames;
            queue_.pop_front();
        }
        return true;
    }

    void finish(unsigned index) {
        auto stream = streams_[index];
        if (stream.epoch) record(index, stream, end);
    }

    void close_streams() {
        if (!active()) return;
        // Fence PCM before sending terminal markers. After revoke, even
        // newly available kernel space cannot admit pending samples.
        for (const auto& packet : queue_) {
            // A blocked END will be rebuilt below from the same cursor.
            if (packet.kind == end) continue;
            ++totals_.unsent_records;
            if (!packet.frames) continue;
            if (!totals_.cancelled) {
                totals_.cancelled_role = packet.index + 1;
                totals_.cancelled_epoch = packet.after.epoch;
                totals_.cancelled_delivery = packet.after.delivery;
                totals_.cancelled_first = packet.after.next - packet.frames;
            }
            totals_.cancelled += packet.frames;
        }
        queue_.clear();
        for (unsigned i = 0; i < streams_.size(); ++i) finish(i);
        (void)pump();
        totals_.unsent_records += queue_.size();
        queue_.clear();
        streams_ = {};
        close(fd_);
        fd_ = -1;
    }

    aa::core::Result<void> on_message(const p::MessageView& message) override {
        if (!ready()) return aa::Error{aa::ErrorCode::ipc_queue_full};
        unsigned i = 0;
        while (i < roles.size() && roles[i] != message.header.channel) ++i;
        auto samples = message.payload;
        if (i == roles.size() || samples.empty() || samples.size() > 8192 ||
            samples.size() % (i == 0 ? 4 : 2)) return aa::Error{aa::ErrorCode::invalid_argument};

        auto stream = streams_[i];
        const auto timestamp = message.header.peer_timestamp_us;
        const bool reset = timestamp && timestamp < stream.last_valid_time;
        if (timestamp) stream.last_valid_time = timestamp;
        stream.delivery = ++delivery_;
        stream.last_time = timestamp;
        if (reset) record(i, stream, discontinuity);
        if (reset || !stream.epoch) {
            stream.epoch = ++epoch_;
            stream.next = 0;
            record(i, stream, start);
        }
        totals_.submitted += samples.size() / (i == 0 ? 4 : 2);
        while (!samples.empty()) {
            const auto count = std::min<std::size_t>(block_, samples.size());
            record(i, stream, pcm, samples.first(count));
            samples = samples.subspan(count);
        }
        if (!pump()) return aa::Error{aa::ErrorCode::transport_io};
        return {};
    }
};
} // namespace managed
