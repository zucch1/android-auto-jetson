// SPDX-License-Identifier: GPL-3.0-or-later
#include <aa/ipc/AudioChannel.hpp>
#include <algorithm>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <poll.h>
#include <string_view>
#include <sys/socket.h>
#include <unistd.h>

using namespace aa::ipc::audio;
namespace {
U64 now() {
    using namespace std::chrono;
    return static_cast<U64>(
        duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count());
}
struct Piece {
    U64 content, duration, first, frames, begin{};
    U64 finish() const { return begin + duration; }
};
struct Track {
    Position pos;
    U64 epoch{}, last{};
    bool ended{};
    size_t pending{};
    std::deque<Piece> pieces;
};
struct Output {
    std::deque<Track> tracks;
    U64 tail{}, held{}, refresh{};
    bool dirty{}, known{};

    bool read(const Block &b, U64 time) {
        if (b.kind == start) {
            if (tracks.size() == stream_limit)
                return false;
            auto &t = tracks.emplace_back();
            t.pos.role = b.role;
            t.pos.stream = b.stream;
            t.pos.generation = 1;
            t.epoch = b.epoch;
        } else {
            auto &t = tracks.back();
            if (b.kind == end)
                t.ended = true;
            else {
                if (held + b.frames > 10 * rate(b.role))
                    return false;
                held += b.frames;
                t.pos.received += b.frames;
                t.last = time;
                ++t.pending;
                t.pieces.push_back({b.content,
                                    b.span ? b.span : b.frames * 1000 * ms / rate(b.role), b.first,
                                    b.frames});
            }
        }
        dirty = true;
        return true;
    }
    // One simulated output clock per role. A later prompt cannot pass an earlier one.
    void advance(U64 time, U64 depth, bool eof) {
        for (auto &t : tracks) {
            auto &p = t.pos;
            if (eof)
                t.ended = true;
            if (t.pieces.empty())
                continue;
            if (!t.pieces.front().begin && !t.ended &&
                p.received - p.presented < depth * rate(p.role) / (1000 * ms) &&
                time - t.last < depth)
                break;
            while (t.pending) {
                auto &piece = t.pieces[t.pieces.size() - t.pending];
                piece.begin = tail >= time ? tail : time + 21 * ms;
                tail = piece.finish();
                --t.pending;
                dirty = true;
            }
            while (!t.pieces.empty()) {
                const auto x = t.pieces.front();
                if (time <= x.begin)
                    break;
                const auto done = std::min(time - x.begin, x.duration) * x.frames / x.duration;
                held -= x.first + done - p.presented;
                p.presented = x.first + done;
                if (done)
                    p.at = x.begin + done * x.duration / x.frames;
                if (done < x.frames)
                    break;
                t.pieces.pop_front();
                dirty = true;
            }
        }
    }
    Schedule snapshot(Byte role, U64 time) const {
        Schedule s{role, 0, 1, 0, 1, 0, time, time + 100 * ms, 1};
        for (const auto &t : tracks) {
            for (const auto &x : t.pieces) {
                if (!t.epoch || (s.count && t.epoch != s.epoch))
                    return s;
                if (!x.begin || s.count == 8) {
                    s.more = s.count != 0;
                    return s;
                }
                s.epoch = t.epoch;
                s.reason = 0;
                const auto elapsed = std::max(time, x.begin) - x.begin;
                s.segments[s.count++] = {x.content + elapsed, x.content + x.duration,
                                         x.begin + elapsed, x.finish()};
            }
        }
        return s;
    }
};

struct Consumer {
    int fd;
    Attach attach;
    U64 depth;
    U64 sequence{};
    Input input{};
    std::array<Output, 4> outputs{};
    bool eof{}, blocked{}, gone{}; // gone: nobody is left to report to

    bool send_record(auto record) {
        record.sequence = sequence + 1;
        auto bytes = encode(record, attach.payload);
        if (bytes.empty())
            return false;
        if (gone)
            return true;
        auto n = send(fd, bytes.data(), bytes.size(), MSG_DONTWAIT | MSG_NOSIGNAL);
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) {
            blocked = true;
            return true;
        }
        if (n < 0 && (errno == EPIPE || errno == ECONNRESET)) {
            gone = true; // What was sent to us before is still played.
            return true;
        }
        if (n != static_cast<ssize_t>(bytes.size()))
            return false;
        ++sequence;
        return true;
    }
    bool receive() {
        for (int i = 0; i < 64 && !eof; ++i) {
            std::array<Byte, 8272> bytes;
            auto n = recv(fd, bytes.data(), bytes.size(), MSG_DONTWAIT | MSG_TRUNC);
            // Once, if AA closed with our reports unread. Its last records follow.
            if (n < 0 && errno == ECONNRESET)
                continue;
            if (n < 0)
                return errno == EAGAIN || errno == EINTR;
            if (!n) {
                eof = true;
                break;
            }
            if (n > static_cast<ssize_t>(bytes.size()))
                return false;
            auto r = decode(Bytes(bytes).first(static_cast<size_t>(n)), attach.payload);
            auto b = r ? std::get_if<Block>(&*r) : nullptr;
            if (!b || !input.accept(*b, attach.payload))
                return false;
            if (b->kind == start)
                for (Byte other = 1; other <= 3; ++other)
                    if (other != b->role &&
                        std::any_of(outputs[other].tracks.begin(), outputs[other].tracks.end(),
                                    [&](const Track &t) { return t.pos.stream == b->stream; }))
                        return false;
            if (!outputs[b->role].read(*b, now()))
                return false;
        }
        return true;
    }
    bool run() {
        for (;;) {
            blocked = false;
            if (!sequence && !send_record(attach))
                return false;
            if (sequence && !receive())
                return false;
            const auto time = now();
            bool empty = true;
            for (Byte role = 1; role <= 3; ++role) {
                auto &o = outputs[role];
                o.advance(time, depth, eof);
                if (!blocked && (o.dirty || time >= o.refresh) && (!o.tracks.empty() || o.known)) {
                    auto s = o.snapshot(role, time);
                    if (!s.count && o.known)
                        s.reason = 2;
                    if ((s.count || o.known) && !send_record(s))
                        return false;
                    if (!blocked) {
                        o.known = s.count;
                        o.dirty = false;
                        o.refresh = time + 25 * ms;
                        for (auto i = o.tracks.begin(); i != o.tracks.end();) {
                            auto p = i->pos;
                            if (p.at && time - p.at < 100 * ms) {
                                p.flags = 1;
                                p.route = 1;
                                p.until = p.at + 100 * ms;
                            } else
                                p.at = 0;
                            if (i->ended && i->pieces.empty())
                                p.flags |= 2;
                            if (!send_record(p))
                                return false;
                            if (blocked) {
                                o.dirty = true;
                                break;
                            }
                            if (p.flags & 2)
                                i = o.tracks.erase(i);
                            else
                                ++i;
                        }
                    }
                }
                empty &= o.tracks.empty();
            }
            if (eof && empty)
                return true;
            const auto wanted = static_cast<short>((eof ? 0 : POLLIN) | (blocked && !gone ? POLLOUT : 0));
            pollfd event{wanted ? fd : -1, wanted, 0};
            if (poll(&event, 1, empty && !blocked ? -1 : 2) < 0 && errno != EINTR)
                return false;
            // An error or a hangup shows in the next recv or send, behind what is left to read.
            if (event.revents & POLLNVAL)
                return false;
        }
    }
};
bool number(std::string_view value, auto &n) {
    const auto last = value.data() + value.size();
    auto [ptr, ec] = std::from_chars(value.data(), last, n);
    return ec == std::errc{} && ptr == last;
}
} // namespace
int main(int argc, char **argv) {
    Consumer c{};
    if (argc != 7 || !number(argv[1], c.fd) || c.fd < 0 || !number(argv[2], c.attach.incarnation) ||
        !number(argv[3], c.attach.grant) || !number(argv[4], c.attach.session) ||
        !number(argv[5], c.attach.payload) || !number(argv[6], c.depth) || c.depth > 300 ||
        encode(c.attach, c.attach.payload).empty()) {
        std::fprintf(
            stderr, "usage: aa-audio-consumer FD INCARNATION GRANT SESSION MAX_PAYLOAD DEPTH_MS\n");
        return 2;
    }
    c.depth *= ms;
    int size = 65536, type = 0;
    socklen_t len = sizeof(type);
    bool ok = getsockopt(c.fd, SOL_SOCKET, SO_TYPE, &type, &len) == 0 && type == SOCK_SEQPACKET &&
              setsockopt(c.fd, SOL_SOCKET, SO_SNDBUF, &size, sizeof(size)) == 0 && c.run();
    close(c.fd);
    std::puts(ok ? R"({"event":"drained"})" : R"({"event":"fault"})");
    return ok ? 0 : 1;
}
