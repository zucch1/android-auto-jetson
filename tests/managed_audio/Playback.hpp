// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "Timeline.hpp"
#include <aa/protocol/Protocol.hpp>
#include <array>
#include <cerrno>
#include <deque>
#include <algorithm>
#include <functional>
#include <span>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

namespace managed {
namespace p = aa::protocol;
using Bytes = std::vector<std::byte>;
constexpr std::array roles{p::ChannelRole::media_audio, p::ChannelRole::guidance_audio,
                           p::ChannelRole::system_audio};

class Playback final {
    using Credit = aa::channels::AvDeliveryId;
    struct Pending {
        Credit credit;
        Id epoch, through;
        Clock::time_point since;
    };
    enum Kind : unsigned { start = 1, pcm, discontinuity, end };
    struct Stream {
        Id epoch{}, next{}, last_time{}, last_valid_time{}, delivery{}, valid_first{};
        Id base{};
        Mapping mapping{};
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
    unsigned block_{}, version_{};
    unsigned header() const { return version_ == 2 ? 96u : 48u; }
    std::array<Stream, 3> admitted_{};
    std::array<std::deque<Pending>, 3> pending_;
    Terms terms_{};
    Ledger ledger_;
    unsigned window_;
    bool closing_{}, pause_decode_{}, backlog_{};
    struct Decode {
        unsigned index;
        Stream stream;
        Bytes samples;
    };
    std::optional<Decode> decoding_;

    ssize_t transmit(const Bytes& bytes) {
        return carrier ? carrier(bytes) : send(fd_, bytes.data(), bytes.size(), MSG_NOSIGNAL);
    }

    void split(unsigned i, Stream stream, std::span<const std::byte> samples) {
        while (!samples.empty()) {
            const auto count = std::min<std::size_t>(block_, samples.size());
            record(i, stream, pcm, samples.first(count));
            samples = samples.subspan(count);
        }
    }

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
        bytes.reserve(header() + samples.size());
        put(bytes, version_, 1);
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
        if (version_ == 2) {
            const auto& map = stream.mapping;
            // Round endpoints, never repeatedly add rounded block lengths.
            const auto offset = [&](Id n) {
                return n * (map.epoch ? map.ppm : 1000000) * 1000 / (index ? 16000 : 48000);
            };
            const auto first = stream.next - stream.base;
            put(bytes, map.epoch, 8);
            put(bytes, map.phone, 8);
            put(bytes, map.content, 8);
            put(bytes, map.ppm, 8);
            put(bytes, map.epoch ? map.at(stream.last_time) + offset(first) : 0, 8);
            put(bytes, offset(first + frames) - offset(first), 8);
        }
        bytes.insert(bytes.end(), samples.begin(), samples.end());
        stream.next += frames;
        // A discontinuity closes the old epoch even if its successor's
        // START stalls. No END is due until that START has been sent.
        const auto after = kind == end || kind == discontinuity ? Stream{} : stream;
        queue_.push_back({std::move(bytes), frames, index, kind, after});
    }

public:
    // Bench only (tests/audio_bench). Another carrier for the same records, with
    // send(2)'s result and errno, and a call before each timeline report.
    std::function<ssize_t(std::span<const std::byte>)> carrier;
    std::function<void()> before_report;
    // The stream instance of a role, and the frames admitted to it so far.
    std::pair<Id, Id> admitted(unsigned i) const { return {admitted_[i].epoch, admitted_[i].next}; }
    Timeline timeline{[this] { return timing_live(); }};
    bool timed() const { return version_ == 2; }
    explicit Playback(unsigned window) : window_(window) {}
    ~Playback() { disconnect(); }
    unsigned window() const { return window_; }
    bool active() const { return fd_ >= 0 && !closing_; }
    bool healthy() const { return ledger_.fault.empty() && !ledger_.eof; }
    bool available(unsigned i) const {
        return active() && healthy() && !decoding_ && pending_[i].size() < window_;
    }
    void pause_decode(bool pause) { pause_decode_ = pause; }
    bool faulted() const { return !ledger_.fault.empty(); }
    bool timing_live() {
        const auto now = Clock::now();
        ledger_.stalled = std::any_of(pending_.begin(), pending_.end(), [&](const auto& q) {
            return !q.empty() && now - q.front().since >= std::chrono::milliseconds(terms_.stall_ms);
        });
        return active() && healthy() && !ledger_.stalled && !backlog_;
    }
    Fields status() {
        const bool live = timeline.refresh();
        auto fields = ledger_.describe(closing_);
        fields["decoding_bytes"] = std::to_string(decoding_ ? decoding_->samples.size() : 0);
        fields["reserved_bytes"] = std::to_string(closing_ ? 0 : window_ * terms_.frames * 8);
        if (timed()) timeline.describe(fields, live);
        return fields;
    }

    void begin_grant(Terms terms) {
        terms_ = terms;
        ledger_ = {};
        version_ = 0;
        timeline.begin();
        closing_ = false;
    }

    void disconnect() {
        if (fd_ >= 0) close(std::exchange(fd_, -1));
    }

    int open(unsigned block, unsigned version) {
        int pair[2];
        if (active() || block < 64 || block > 8192 || block % 4 ||
            socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, pair))
            return -1;
        // Make pressure reproducible even with a single wired delivery
        // split into small blocks. Allow one maximum packet plus overhead.
        const int size = 16384;
        // Mark every inbound record, including empty packets, with ancillary data.
        const int enabled = 1;
        if (setsockopt(pair[0], SOL_SOCKET, SO_SNDBUF, &size, sizeof size) ||
            setsockopt(pair[0], SOL_SOCKET, SO_PASSCRED, &enabled, sizeof enabled)) {
            close(pair[0]);
            close(pair[1]);
            return -1;
        }
        fd_ = pair[0];
        block_ = block;
        version_ = version;
        return pair[1];
    }

    // Ordinary calls yield after one batch. Confirmation must observe an
    // empty return path, even if sending END failed in the other direction.
    bool reports(std::optional<Clock::time_point> until = {}) {
        return drain_reports(closing_, until);
    }

private:
    bool drain_reports(bool allow_drop, std::optional<Clock::time_point> until = {}) {
        // Fence old ranges before a late watermark can retire a stalled credit.
        if (timed()) timeline.refresh();
        backlog_ = false;
        if (fd_ < 0) return true;
        for (unsigned n = 0; until ? Clock::now() < *until : n < 64; ++n) {
            std::array<unsigned char, sizeof(Timeline::Report)> bytes{};
            // Deliberately omit the control buffer. Linux sets MSG_CTRUNC for
            // the per-record credentials, never for EOF. Hangup alone can be
            // visible while empty and nonempty packets are still queued.
            iovec payload{bytes.data(), bytes.size()};
            msghdr message{};
            message.msg_iov = &payload;
            message.msg_iovlen = 1;
            const auto size = recvmsg(fd_, &message, MSG_TRUNC);
            if (size < 0 && errno == EINTR) continue;
            if (size < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return true;
            if (size < 0) {
                ledger_.fault.emplace("fault", "report_io");
                return false;
            }
            if (size == 0 && !(message.msg_flags & MSG_CTRUNC)) {
                pollfd peer{fd_, POLLRDHUP, 0};
                if (poll(&peer, 1, 0) < 0) {
                    if (errno == EINTR) continue;
                    return false;
                }
                if (peer.revents & (POLLHUP | POLLRDHUP)) {
                    ledger_.eof = true;
                    return true;
                }
            }
            Timeline::Report v{};
            for (unsigned i = 0; i < bytes.size(); ++i)
                v[i / 8] |= Id{bytes[i]} << (8 * (i % 8));
            if (timed() && size == static_cast<ssize_t>(sizeof v)) {
                if (before_report) before_report();
                if (!closing_ && !timeline.receive(v))
                    ledger_.fault.emplace("fault", "invalid_timeline");
                continue;
            }
            auto it = ledger_.epochs.find(v[0]);
            if (size != 48 || it == ledger_.epochs.end() ||
                !it->second.report(v[1], v[2], v[3], v[4], v[5], allow_drop)) {
                ledger_.fault.emplace("fault", "invalid_report");
            }
        }
        backlog_ = true;
        return false;
    }

public:
    void pump() {
        if (!healthy() && !closing_) return;
        if (decoding_) {
            split(decoding_->index, decoding_->stream, decoding_->samples);
            decoding_.reset();
        }
        while (!queue_.empty()) {
            const auto& packet = queue_.front();
            const auto n = transmit(packet.bytes);
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
            if (n != static_cast<ssize_t>(packet.bytes.size())) {
                reports();
                ledger_.eof = true;
                return;
            }
            streams_[packet.index] = packet.after;
            if (packet.frames) {
                ledger_.epochs.at(packet.after.epoch).sent += packet.frames;
                ledger_.queued -= packet.bytes.size() - header();
            }
            queue_.pop_front();
        }
    }

    template<class Complete>
    void replenish(Complete complete) {
        if (!active() || !healthy()) return;
        for (auto& q : pending_) {
            while (!q.empty()) {
                const auto& item = q.front();
                if (ledger_.epochs.at(item.epoch).presented < item.through) break;
                // Every newly issued credit can also need a fresh epoch.
                const auto unused = roles.size() * window_ - ledger_.outstanding;
                if (ledger_.epochs.size() + unused >= Ledger::limit) return;
                // Retire the entire delivery before returning its reserved slot.
                const auto id = item.credit;
                q.pop_front();
                --ledger_.outstanding;
                if (!complete(id)) {
                    ledger_.fault.emplace("fault", "ack_failed");
                    return;
                }
                ++ledger_.acks;
            }
        }
    }

    void finish(unsigned i) {
        auto& stream = admitted_[i];
        if (stream.epoch) record(i, stream, end);
        stream = {};
    }

    bool drained(unsigned i) const { return pending_[i].empty(); }

    bool close_streams() {
        closing_ = true;
        // Ignore queued schedules immediately. Watermarks already waiting
        // on the socket still belong to live playback, where drops are illegal.
        drain_reports(false);
        // Never flush unsent PCM during revoke. Rebuild END only for STARTs
        // the kernel saw, at the exact boundary of the sent prefix.
        ledger_.unsent_records = queue_.size() + (decoding_ ? 1u : 0u);
        decoding_.reset();
        queue_.clear();
        for (unsigned i = 0; i < streams_.size(); ++i) {
            if (streams_[i].epoch) record(i, streams_[i], end);
            pending_[i].clear();
        }
        pump();
        ledger_.unsent_records += queue_.size();
        queue_.clear();
        streams_ = {};
        admitted_ = {};
        ledger_.queued = ledger_.outstanding = 0;
        // Half-close so the mixer can still return its final watermarks.
        return fd_ < 0 || shutdown(fd_, SHUT_WR) == 0 || errno == ENOTCONN;
    }

    bool can_start(unsigned i, Id timestamp) const {
        const auto& s = admitted_[i];
        return ledger_.epochs.size() < Ledger::limit ||
               (s.epoch && (!timestamp || timestamp >= s.last_valid_time));
    }

    void oversize(unsigned i, Id timestamp, unsigned frames) {
        const auto& stream = admitted_[i];
        const bool reset = timestamp && timestamp < stream.last_valid_time;
        ledger_.fault = {{"fault", "oversize"}, {"fault.role", std::to_string(i + 1)},
            {"fault.delivery", std::to_string(++delivery_)},
            {"fault.epoch", std::to_string(reset || !stream.epoch ? ++epoch_ : stream.epoch)},
            {"fault.first", std::to_string(reset ? 0 : stream.next)},
            {"fault.frames", std::to_string(frames)}};
    }

    aa::core::Result<void> submit(const p::MessageView& message, Credit credit) {
        unsigned i = 0;
        while (i < roles.size() && roles[i] != message.header.channel) ++i;
        const auto samples = message.payload;
        const auto timestamp = message.header.peer_timestamp_us;
        if (i == roles.size() || !available(i) || !can_start(i, timestamp))
            return aa::Error{aa::ErrorCode::ipc_queue_full};
        auto& stream = admitted_[i];
        const bool reset = timestamp && timestamp < stream.last_valid_time;
        const auto frames = samples.size() / (i == 0 ? 4 : 2);
        if (frames > terms_.frames) {
            oversize(i, timestamp, static_cast<unsigned>(frames));
            return {}; // Keep the AAP credit pending. No part entered playback.
        }
        stream.delivery = ++delivery_;
        stream.last_time = timestamp;
        if (reset) {
            stream.mapping = {};
            record(i, stream, discontinuity);
        }
        if (timed()) {
            // Knots are integer microseconds. Ceil only for their comparisons:
            // a fractional tail covers the entire last integer knot.
            const Id rate = i ? 16000 : 48000;
            const auto coverage_us = (frames * 1000000 + rate - 1) / rate;
            stream.mapping = timeline.stamp(i, timestamp, coverage_us);
        }
        stream.base = reset ? 0 : stream.next;
        if (reset || !stream.epoch) {
            stream.epoch = ++epoch_;
            stream.next = 0;
            record(i, stream, start);
        }
        auto& e = ledger_.epochs[stream.epoch];
        e.role = i + 1;
        if (timestamp) {
            if (reset) ++e.suspected;
            else if (stream.last_valid_time) {
                const auto elapsed = timestamp - stream.last_valid_time;
                const auto expected = (stream.next - stream.valid_first) * 1000000 / (i ? 16000 : 48000);
                if (elapsed > expected + 1 || elapsed + 1 < expected) ++e.suspected;
            }
            stream.last_valid_time = timestamp;
            stream.valid_first = stream.next;
        }
        e.submitted += frames;
        // PCM is already decoded. The fault hook interrupts frame processing
        // after the first block, retaining the borrowed suffix for the next turn.
        if (pause_decode_) {
            auto cursor = stream;
            const auto count = samples.size() > block_ ? block_ : 0u;
            if (count) record(i, cursor, pcm, samples.first(count));
            const auto tail = samples.subspan(count);
            decoding_.emplace(Decode{i, cursor, Bytes(tail.begin(), tail.end())});
        } else split(i, stream, samples);
        stream.next += frames;
        pending_[i].push_back({credit, stream.epoch, stream.next, Clock::now()});
        ++ledger_.outstanding;
        ledger_.queued += samples.size();
        ledger_.peak = std::max(ledger_.peak, ledger_.queued);
        return {};
    }
};
} // namespace managed
