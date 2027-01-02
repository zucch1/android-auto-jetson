// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/ipc/AudioControl.hpp>

#include <gtest/gtest.h>

#include <array>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <map>
#include <poll.h>
#include <sys/socket.h>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace aa::ipc::test {

// Infotainment's end of one endpoint. It checks every record it reads.
class Audiod {
public:
    Audiod(AudioEndpoint endpoint, std::uint64_t incarnation, std::uint64_t grant, std::uint64_t session)
        : fd_(std::move(endpoint.fd)), attach_{endpoint.max_payload, 1, incarnation, grant, session} {}
    using Byte = audio::Byte;
    using Clock = std::chrono::steady_clock;
    struct Heard {
        Byte role{};
        std::uint64_t frames{}, presented{}, unknown{}, epoch{};
        std::uint32_t end{};
        bool final{};
    };
    bool send(audio::Record record) {
        std::visit([&](auto& r) { if constexpr (!std::is_same_v<std::decay_t<decltype(r)>, audio::Block>) r.sequence = sequence_ + 1; }, record);
        const auto bytes = audio::encode(record, attach_.payload);
        if (bytes.empty()) return false;
        while (::send(fd_.get(), bytes.data(), bytes.size(), MSG_NOSIGNAL) != static_cast<ssize_t>(bytes.size())) {
            ::pollfd room{fd_.get(), POLLOUT, 0};
            if (errno != EAGAIN || ::poll(&room, 1, 1000) != 1) return false;
        }
        ++sequence_;
        return true;
    }
    bool attach() { return send(attach_); }
    bool garbage() { return ::send(fd_.get(), "x", 1, MSG_NOSIGNAL) == 1; }
    // Reads what is there, at most `limit` records.
    void read(int limit = 1 << 20) {
        std::array<Byte, 8272> bytes;
        while (!eof && limit-- > 0) {
            const auto size = ::recv(fd_.get(), bytes.data(), bytes.size(), MSG_DONTWAIT);
            // Linux says ECONNRESET once if AA closed with our records unread.
            if (size < 0 && errno == ECONNRESET) continue;
            if (size < 0) return;
            if (size == 0) { eof = true; return; }
            const auto record = audio::decode(audio::Bytes{bytes}.first(static_cast<std::size_t>(size)), attach_.payload);
            ASSERT_TRUE(record);
            const auto& block = std::get<audio::Block>(*record);
            ASSERT_TRUE(input_.accept(block, attach_.payload));
            ++records;
            auto& stream = streams[block.stream];
            stream.role = block.role;
            if (block.kind == audio::start) stream.epoch = block.epoch;
            if (block.kind == audio::end) stream.end = block.reason;
            stream.frames += block.frames;
            for (const auto byte : block.samples) heard[block.role].push_back(byte);
        }
    }
    bool report(std::uint64_t id, std::uint64_t presented, bool final = false, std::uint64_t unknown = 0) {
        auto& stream = streams.at(id);
        audio::Position p;
        p.role = stream.role;
        p.stream = id;
        p.received = stream.frames;
        p.presented = stream.presented = presented;
        p.unknown = stream.unknown = unknown;
        p.cancelled = final ? stream.frames - presented - unknown : 0;
        p.flags = final ? 2 : 0;
        p.generation = 1;
        if (presented && !unknown) {
            const auto now = static_cast<std::uint64_t>(Clock::now().time_since_epoch().count());
            p.flags |= 1;
            p.route = 1;
            p.at = now;
            p.until = now + 100 * audio::ms;
        }
        stream.final = final;
        return send(p);
    }
    void present_all() { for (auto& [id, stream] : streams) if (!stream.final) { EXPECT_TRUE(report(id, stream.frames)); } }
    void settle_all() { for (auto& [id, stream] : streams) if (!stream.final) { EXPECT_TRUE(report(id, stream.presented, true, stream.unknown)); } }
    void close() { fd_ = {}; }
    int fd() const { return fd_.get(); }

    std::map<std::uint64_t, Heard> streams;
    std::array<std::vector<Byte>, 4> heard;
    int records{};
    bool eof{};

private:
    SharedFd fd_;
    audio::Attach attach_;
    audio::Input input_;
    std::uint64_t sequence_{};
};

} // namespace aa::ipc::test
