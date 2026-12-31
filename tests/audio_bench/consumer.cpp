// SPDX-License-Identifier: GPL-3.0-or-later
// The infotainment side: mixes the roles on one output clock and publishes a
// forward schedule. No ducking, volume or rate correction. Never discards.
#include "Bench.hpp"

#include <spa/param/param.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <deque>
#include <map>
#include <mutex>
#include <utility>

namespace bench {
namespace {
constexpr Id validity = 80 * ms, refresh = 30 * ms, margin = 10 * ms;

// Content positions and output positions count 48 kHz frames.
struct Chunk {
    Id epoch{}, first{}, start{};
    std::vector<float> samples;  // left channel, at 48 kHz
    Id end() const { return start + samples.size(); }
};
struct Role {
    std::deque<Chunk> queue;
    Id epoch{}, origin{};
    bool open{}, placed{};
};
struct Route {
    class Consumer* owner{};
    pw_stream* stream{};
    unsigned number{};
    Id position{}, anchor{}, anchored_at{}, delay{};  // frame `anchor` leaves at `anchored_at` + `delay`
};
struct Inlet {
    class Consumer* owner{};
    pw_stream* stream{};
};
struct Range {
    Id first{}, end{}, sent{};
};
struct Watermark {
    Id accepted{}, presented{};
    bool dirty{};
};

class Consumer {
    Loop loop_;
    const std::string dir_;
    const bool pipewire_;
    const Id depth_;
    const std::string inject_;
    int fd_ = -1;
    Id base_{};
    spa_source* wake_{};

    std::mutex mutex_;  // shared with the data thread
    std::array<Role, 3> roles_;
    std::array<Route, 2> routes_;
    std::array<Inlet, 3> inlets_;
    std::deque<std::pair<std::vector<std::byte>, std::vector<std::byte>>> inbox_;
    unsigned route_{};
    bool mapped_{}, playing_{}, moved_{}, begins_fresh_{}, lost_{};
    Id shift_{}, begin_{}, cursor_{}, mapped_at_{}, route_ready_{};
    struct Done {
        Id at, epoch, presented;
    };
    std::deque<Done> done_;

    std::deque<Range> ranges_;
    Id scheduled_{}, generation_{}, received_{};
    Id ahead_ = UINT64_MAX;  // the smallest arrival time minus content time while filling
    bool announced_{};
    std::map<Id, Watermark> watermarks_;

    Route& route() { return routes_[route_]; }
    static Id span(Id frames) { return frames * 1'000'000'000 / rate; }

    // --- data thread ---
    void render(Route& r) {
        auto* b = pw_stream_dequeue_buffer(r.stream);
        if (!b) return;
        auto& data = b->buffer->datas[0];
        auto* out = static_cast<float*>(data.data);
        const auto room = data.maxsize / 8;
        const auto count = b->requested ? std::min<Id>(b->requested, room) : std::min<Id>(1024, room);
        std::fill_n(out, count * 2, 0.0F);
        pw_time time{};
        pw_stream_get_time_n(r.stream, &time, sizeof time);
        const std::scoped_lock lock(mutex_);
        const Id at = static_cast<Id>(time.now);
        r.delay = time.rate.denom ? static_cast<Id>(std::max<std::int64_t>(0, time.delay)) * time.rate.num * 1'000'000'000 / time.rate.denom : 0;
        const auto expected = r.anchored_at + span(r.position - r.anchor);
        if (!r.anchored_at || std::max(at, expected) - std::min(at, expected) > ms) {
            // First cycle, or the output stood still: everything after moves.
            // The sink may already be past this cycle, so give it silence only.
            r.anchor = r.position;
            r.anchored_at = at;
            if (&r == &route()) {
                moved_ = true;
                shift_ += count;
                begin_ = std::max(begin_, r.position) + count;
            }
        } else if (&r == &route() && mapped_) {
            mix(out, count);
        }
        // Withdraw a schedule that no longer holds now, not at the next tick.
        if (moved_ || (announced_ && !mapped_)) pw_loop_signal_event(loop_.get(), wake_);
        r.position += count;
        const Id left = r.anchored_at + r.delay + span(r.position - r.anchor);
        for (const auto& role : roles_)
            if (role.epoch && role.placed) mark(role, left);
        data.chunk->offset = 0;
        data.chunk->stride = 8;
        data.chunk->size = static_cast<std::uint32_t>(count * 8);
        pw_stream_queue_buffer(r.stream, b);
    }

    void mark(const Role& role, Id left) {
        const auto i = static_cast<unsigned>(&role - roles_.data()) + 1;
        if (!playing_) return;
        const auto position = std::max(cursor_, role.origin) - role.origin;
        const auto limit = watermarks_.contains(role.epoch) ? watermarks_[role.epoch].accepted : 0;
        done_.push_back({left, role.epoch, std::min(position / up(i), limit)});
    }

    void mix(float* out, Id count) {
        auto& r = route();
        for (Id i = 0; i < count; ++i) {
            const auto position = r.position + i;
            if (position < begin_) continue;
            playing_ = true;
            const auto at = position - shift_;
            bool more = false;
            for (auto& role : roles_) {
                while (!role.queue.empty() && role.queue.front().end() <= at) role.queue.pop_front();
                if (role.queue.empty() && role.open && role.placed) {
                    // Nothing to play for an open role. Hold all of them here.
                    mapped_ = false;
                    cursor_ = at;
                    return;
                }
                more |= !role.queue.empty() || role.open;
            }
            cursor_ = at;
            if (!more) {
                mapped_ = false;
                return;
            }
            float sum = 0;
            for (const auto& role : roles_)
                if (!role.queue.empty() && role.queue.front().start <= at)
                    sum += role.queue.front().samples[at - role.queue.front().start];
            out[2 * i] = out[2 * i + 1] = sum;
            cursor_ = at + 1;
        }
    }

    void accept(pw_stream* stream) {
        while (auto* b = pw_stream_dequeue_buffer(stream)) {
            const auto* meta = static_cast<const std::byte*>(
                spa_buffer_find_meta_data(b->buffer, record_meta, header_size));
            const auto& data = b->buffer->datas[0];
            if (meta && data.chunk->size <= block_size) {
                const auto* pcm = static_cast<const std::byte*>(data.data) + data.chunk->offset;
                const std::scoped_lock lock(mutex_);
                inbox_.emplace_back(std::vector(meta, meta + header_size), std::vector(pcm, pcm + data.chunk->size));
            }
            pw_stream_queue_buffer(stream, b);
        }
        pw_loop_signal_event(loop_.get(), wake_);
    }

    // --- main thread, all with the lock held ---
    void record(const std::byte* h, const std::byte* pcm, std::size_t size) {
        const auto kind = std::to_integer<unsigned>(h[1]), number = std::to_integer<unsigned>(h[2]);
        if (!number || number > 3) return;
        auto& role = roles_[number - 1];
        const Id epoch = word(h + 16), first = word(h + 32), content = word(h + 80);
        if (kind == 1) {
            role.epoch = epoch;
            role.open = true;
            if (std::none_of(roles_.begin(), roles_.end(), [](const Role& r) { return !r.queue.empty(); })) ahead_ = UINT64_MAX;
            role.placed = false;
            watermarks_[epoch] = {};
        } else if (role.epoch != epoch) {
            return;  // left over from a grant that ended
        } else if (kind != 2) {
            role.open = false;
        } else {
            const auto step = 2 * channels(number);
            Chunk chunk{epoch, first, 0, {}};
            if (!role.placed) {
                role.origin = static_cast<Id>(std::llround(static_cast<double>(content) * rate / 1e9)) - first * up(number);
                role.placed = true;
                if (playing_ && role.origin < cursor_) {
                    std::printf("{\"event\":\"late_start\"}\n");
                    std::fflush(stdout);
                }
            }
            chunk.start = role.origin + first * up(number);
            for (std::size_t i = 0; i + step <= size; i += step) {
                const auto value = static_cast<float>(static_cast<std::int16_t>(word(pcm + i, 2))) / 32768.0F;
                chunk.samples.insert(chunk.samples.end(), up(number), value);
            }
            received_ += chunk.samples.size();
            // The judge must notice a block that is counted but not heard.
            if (inject_ == "loss" && number == 1 && received_ > 10 * rate && !std::exchange(lost_, true))
                std::fill(chunk.samples.begin(), chunk.samples.end(), 0.0F);
            auto& mark = watermarks_[epoch];
            mark.accepted = first + size / step;
            mark.dirty = true;
            role.queue.push_back(std::move(chunk));
            // The first delivery may itself be late. Start from the earliest one.
            const Id ahead = mono() - content;
            if (mapped_ && begins_fresh_ && ahead < ahead_ && begin_ > route().position + rate / 20) mapped_ = false;
            ahead_ = std::min(ahead_, ahead);
        }
        place();
    }

    // Choose when the content at the cursor leaves the selected output.
    void place() {
        auto& r = route();
        if (mapped_ || !r.anchored_at || mono() < route_ready_) return;
        bool any = false;
        Id lowest = UINT64_MAX;
        for (const auto& role : roles_) {
            if (role.queue.empty()) {
                if (role.open && role.placed) return;  // still nothing to play
                continue;
            }
            any = true;
            lowest = std::min(lowest, std::max(role.queue.front().start, playing_ ? cursor_ : 0));
        }
        if (!any) return;
        begins_fresh_ = !playing_ || lowest > cursor_ + rate / 20;
        if (begins_fresh_) {
            playing_ = false;
            cursor_ = lowest;
        }
        const Id soon = mono() + margin;
        const Id at = begins_fresh_ ? std::max(soon, ahead_ + span(cursor_) + depth_) : soon;
        const auto wanted = r.anchor + (std::max(at, r.anchored_at) - r.anchored_at) * rate / 1'000'000'000;
        begin_ = std::max(wanted, r.position + 1);
        shift_ = begin_ - cursor_;
        mapped_ = true;
        if (!mapped_at_) mapped_at_ = mono();
        barrier(r.number);
    }

    Id content_epoch_{};

    void report(const std::array<Id, 13>& r) { [[maybe_unused]] const auto n = send(fd_, r.data(), sizeof r, MSG_NOSIGNAL); }

    // A new generation withdraws every schedule sent before it. Route 0 is unknown.
    void barrier(unsigned number) {
        ranges_.clear();
        scheduled_ = cursor_;
        moved_ = false;
        announced_ = number != 0;
        report({3, number, ++generation_, content_epoch_, 0, 0, 0, 0, 0, 0, 0, 0, 0});
    }

    Id leaves(Id content) {
        const auto& r = route();
        const Id at = r.anchored_at + span(content + shift_ - r.anchor);
        if (inject_ == "schedule") return at + 12 * ms;
        if (inject_ == "drift") return at + (at - std::min(at, mapped_at_)) / 2000;  // 500 ppm
        return at;
    }

    void publish() {
        if (!mapped_) {
            if (announced_) barrier(0);
            return;
        }
        if (moved_) barrier(route().number);
        Id end = scheduled_;
        for (const auto& role : roles_)
            if (!role.queue.empty()) end = std::max(end, role.queue.back().end());
        if (end > scheduled_) {
            ranges_.push_back({scheduled_, end, 0});
            scheduled_ = end;
        }
        while (!ranges_.empty() && ranges_.front().end <= cursor_) ranges_.pop_front();
        const Id now = mono();
        for (auto& range : ranges_) {
            if (now - range.sent < refresh) continue;
            range.sent = now;
            report({1, route().number, generation_, content_epoch_, now - base_, now - base_ + validity,
                    span(range.first), span(range.end), range.first + shift_, range.end + shift_,
                    leaves(range.first) - base_, leaves(range.end) - base_, route().delay});
        }
    }

    void acknowledge() {
        const Id now = mono();
        while (!done_.empty() && done_.front().at <= now) {
            auto& mark = watermarks_[done_.front().epoch];
            if (done_.front().presented > mark.presented) {
                mark.presented = done_.front().presented;
                mark.dirty = true;
            }
            done_.pop_front();
        }
        for (auto& [epoch, mark] : watermarks_) {
            if (!mark.dirty) continue;
            const std::array<Id, 6> r{epoch, mark.accepted, mark.presented, 0, 0, 0};
            if (send(fd_, r.data(), sizeof r, MSG_NOSIGNAL) < 0) return;
            mark.dirty = false;
        }
    }

    void turn() {
        const std::scoped_lock lock(mutex_);
        for (; !inbox_.empty(); inbox_.pop_front())
            take(inbox_.front().first.data(), inbox_.front().second.data(), inbox_.front().second.size());
        place();
        publish();
        acknowledge();
    }

    void take(const std::byte* h, const std::byte* pcm, std::size_t size) {
        if (const auto epoch = word(h + 48)) content_epoch_ = epoch;
        record(h, pcm, size);
    }

    void read_socket() {
        std::array<std::byte, header_size + block_size> bytes;
        for (;;) {
            const auto n = recv(fd_, bytes.data(), bytes.size(), MSG_DONTWAIT);
            if (n == 0) return loop_.quit();
            if (n < 0 && errno != EAGAIN) return loop_.quit();
            if (n < 0) break;
            const std::scoped_lock lock(mutex_);
            if (static_cast<std::size_t>(n) >= header_size)
                take(bytes.data(), bytes.data() + header_size, static_cast<std::size_t>(n) - header_size);
        }
        turn();
    }

    void connect() {
        sockaddr_un address{};
        address.sun_family = AF_UNIX;
        (dir_ + "/aa.sock").copy(address.sun_path, sizeof address.sun_path - 1);
        const int peer = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
        char control[CMSG_SPACE(sizeof(int))]{};
        iovec part{&base_, sizeof base_};
        msghdr message{};
        message.msg_iov = &part;
        message.msg_iovlen = 1;
        message.msg_control = control;
        message.msg_controllen = sizeof control;
        if (::connect(peer, reinterpret_cast<sockaddr*>(&address), sizeof address) ||
            recvmsg(peer, &message, MSG_CMSG_CLOEXEC) != sizeof base_ || !CMSG_FIRSTHDR(&message)) std::exit(1);
        std::copy_n(reinterpret_cast<const char*>(CMSG_DATA(CMSG_FIRSTHDR(&message))), sizeof fd_, reinterpret_cast<char*>(&fd_));
        close(peer);
    }

    void command(const std::string& line) {
        if (line == "quit") return loop_.quit();
        if (!line.starts_with("route ")) return;
        const std::scoped_lock lock(mutex_);
        std::printf("{\"event\":\"route\",\"at\":%lu}\n", mono());
        std::fflush(stdout);
        mapped_ = false;
        barrier(0);
        route_ = static_cast<unsigned>(line.back() - '1') & 1;
        route_ready_ = mono() + 150 * ms;  // a new device takes time to open
    }

public:
    Consumer(const std::string& dir, bool pipewire, unsigned depth_ms, const std::string& inject)
        : dir_(dir), pipewire_(pipewire), depth_(depth_ms * ms), inject_(inject) {}

    int run() {
        wake_ = loop_.wake([this] { turn(); });
        static pw_stream_events outputs{}, inputs{};
        outputs.version = inputs.version = PW_VERSION_STREAM_EVENTS;
        outputs.process = [](void* data) {
            auto& r = *static_cast<Route*>(data);
            r.owner->render(r);
        };
        inputs.process = [](void* data) {
            auto& i = *static_cast<Inlet*>(data);
            i.owner->accept(i.stream);
        };
        inputs.param_changed = [](void* data, std::uint32_t id, const spa_pod* param) {
            if (param && id == SPA_PARAM_Format) carrier_params(static_cast<Inlet*>(data)->stream, param);
        };
        for (unsigned i = 0; i < 2; ++i) {
            routes_[i].owner = this;
            routes_[i].number = i + 1;
            open_stream(routes_[i].stream, loop_.get(), {"aab-out-" + std::to_string(i + 1), true, false, rate, 2},
                                            &outputs, &routes_[i]);
        }
        for (unsigned role = 1; pipewire_ && role <= 3; ++role) {
            auto& inlet = inlets_[role - 1];
            inlet.owner = this;
            open_stream(inlet.stream, loop_.get(), {"aab-in-" + std::to_string(role), false, true, rate / up(role),
                                       channels(role)}, &inputs, &inlet);
        }
        connect();
        loop_.readable(fd_, [this] { read_socket(); });
        loop_.commands([this](const auto& line) { command(line); });
        loop_.every(10 * ms, [this] { turn(); });
        std::printf("{\"event\":\"ready\"}\n");
        std::fflush(stdout);
        loop_.run();
        return 0;
    }
};
} // namespace

int consumer(const std::string& dir, bool pipewire, unsigned depth_ms, const std::string& inject) {
    static Consumer consumer(dir, pipewire, depth_ms, inject);
    return consumer.run();
}
} // namespace bench
