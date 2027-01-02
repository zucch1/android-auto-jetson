// SPDX-License-Identifier: GPL-3.0-or-later
// The Android Auto side: a recorded arrival pattern feeds the slice 1-3
// prototype (credits, ledger, timeline) over the chosen carrier.
#include "Bench.hpp"
#include "../managed_audio/Playback.hpp"

#include <spa/param/param.h>
#include <sys/un.h>

#include <fstream>
#include <mutex>
#include <sstream>
#include <thread>

namespace bench {
namespace {
constexpr unsigned media_frames = 2048, mono_frames = 768;  // assumed: the traces hold media only

struct Carrier {
    pw_stream* stream{};
    bool idle{true}, streaming{};
};

// A log that another thread writes. A busy disk stalled this process for half a
// second when it wrote by itself, which then looked like a late phone.
class Log {
    std::FILE* file_;
    std::mutex mutex_;
    std::string text_;
    bool good_ = true;
    std::jthread writer_;

    void flush() {
        std::string text;
        {
            const std::scoped_lock lock(mutex_);
            text.swap(text_);
        }
        good_ &= std::fwrite(text.data(), 1, text.size(), file_) == text.size();
    }

public:
    explicit Log(const std::string& path) : file_(std::fopen(path.c_str(), "w")) {
        if (!file_) std::exit(1);
        writer_ = std::jthread([this](std::stop_token stop) {
            for (; !stop.stop_requested(); std::this_thread::sleep_for(std::chrono::milliseconds(100))) flush();
        });
    }
    void add(std::initializer_list<Id> values, const std::string& name = {}) {
        std::string line = name;
        for (const auto value : values) line += (line.empty() ? "" : ",") + std::to_string(value);
        const std::scoped_lock lock(mutex_);
        text_ += line + "\n";
    }
    bool close() {
        writer_.request_stop();
        writer_.join();
        flush();
        return !std::fclose(file_) && good_;
    }
};

class Source {
    Loop loop_;
    const std::string dir_;
    const bool pipewire_;
    const unsigned window_, block_;
    const Id base_ = mono() - ms;
    std::vector<Id> late_;  // how late each recorded delivery came, slow wander removed
    managed::Playback playback_;
    std::array<Carrier, 3> carriers_{};
    int listener_ = -1;
    Id now_{}, credit_{}, stalled_until_{};
    Id knot_{};  // phone microsecond of content time 1 in this grant
    unsigned known_ = 4;  // bit 0 the schedule, bit 1 the observed position; 4 before the first look
    Id known_since_{};
    bool armed_{}, granted_{};
    unsigned tick_{};
    Log packets_, timeline_, states_;

    struct Segment {
        std::string name;
        unsigned mask{};
        Id start{}, length{};
        std::array<Id, 3> sent{};
        bool active{}, finishing{};
    } segment_;
    std::array<Id, 3> position_{};
    std::size_t trace_at_ = 234;  // past the burst that opens a session

    static Id period(unsigned i) { return i ? mono_frames * Id{1'000'000'000} / 16000 : media_frames * Id{1'000'000'000} / rate; }

    void load(const std::string& path, bool usb) {
        std::ifstream file(path);
        std::vector<double> at{0};
        for (double gap; file >> gap;) at.push_back(at.back() + gap);
        if (at.size() < 100) std::exit(2);
        const double step = at.back() / static_cast<double>(at.size() - 1);
        for (std::size_t i = 0; i < at.size(); ++i) at[i] -= step * static_cast<double>(i);
        // Keep the bursts and droughts. A mixer that corrects its rate would
        // follow the slow wander, and this one does not, so take out what 5 s
        // around a delivery have in common.
        constexpr std::size_t around = 117;
        for (std::size_t i = 0; i < at.size(); ++i) {
            const auto from = at.begin() + static_cast<long>(i - std::min(i, around));
            const auto to = at.begin() + static_cast<long>(std::min(at.size(), i + around + 1));
            late_.push_back(static_cast<Id>(at[i] - *std::min_element(from, to)));
        }
        if (usb) {
            const auto peak = *std::max_element(late_.begin(), late_.end());
            if (!peak) std::exit(2);
            for (auto& delay : late_) delay = delay * (45 * ms) / peak;
        }
    }

    ssize_t carry(std::span<const std::byte> record) {
        const auto i = std::to_integer<unsigned>(record[2]) - 1;
        auto& c = carriers_[i];
        // Without this wait PipeWire 1.0.5 overwrites records while the
        // consumer is stalled. One record is in flight per role.
        auto* b = c.streaming && c.idle ? pw_stream_dequeue_buffer(c.stream) : nullptr;
        if (!b) {
            errno = EAGAIN;
            return -1;
        }
        auto* header = static_cast<spa_meta_header*>(
            spa_buffer_find_meta_data(b->buffer, SPA_META_Header, sizeof(spa_meta_header)));
        auto* meta = spa_buffer_find_meta_data(b->buffer, record_meta, header_size);
        if (!header || !meta) {
            std::fprintf(stderr, "the PipeWire link dropped the metadata\n");
            std::exit(1);
        }
        *header = {};
        header->pts = static_cast<std::int64_t>(word(&record[80]));
        header->seq = word(&record[24]);
        if (record[1] == std::byte{3}) header->flags = SPA_META_HEADER_FLAG_DISCONT;
        std::copy_n(record.begin(), header_size, static_cast<std::byte*>(meta));
        auto& data = b->buffer->datas[0];
        std::copy(record.begin() + header_size, record.end(), static_cast<std::byte*>(data.data));
        data.chunk->offset = 0;
        data.chunk->stride = static_cast<int>(2 * channels(i + 1));
        data.chunk->size = static_cast<std::uint32_t>(record.size() - header_size);
        c.idle = false;
        pw_stream_queue_buffer(c.stream, b);
        pw_stream_trigger_process(c.stream);
        return static_cast<ssize_t>(record.size());
    }

    void open_carriers() {
        static pw_stream_events events{};
        events.version = PW_VERSION_STREAM_EVENTS;
        events.param_changed = [](void* data, std::uint32_t id, const spa_pod* param) {
            if (param && id == SPA_PARAM_Format) carrier_params(static_cast<Carrier*>(data)->stream, param);
        };
        events.state_changed = [](void* data, pw_stream_state, pw_stream_state state, const char*) {
            auto& c = *static_cast<Carrier*>(data);
            c.streaming = state == PW_STREAM_STATE_STREAMING;
            c.idle = true;
            if (!c.streaming && c.stream) pw_stream_flush(c.stream, false);
        };
        events.trigger_done = [](void* data) { static_cast<Carrier*>(data)->idle = true; };
        for (unsigned role = 1; role <= 3; ++role) {
            auto& c = carriers_[role - 1];
            open_stream(c.stream, loop_.get(), {"aab-role-" + std::to_string(role), true, true,
                                   rate / up(role), channels(role)}, &events, &c);
        }
        playback_.carrier = [this](auto record) { return carry(record); };
    }

    // One consumer at a time. A new connection is a new grant.
    void grant() {
        const int peer = accept4(listener_, nullptr, nullptr, SOCK_CLOEXEC);
        if (peer < 0) return;
        if (granted_) revoke("replaced");
        playback_.begin_grant({media_frames, window_ * media_frames * 8, 500, 1000});
        now_ = knot_ = 0;  // begin_grant() starts a new clock
        advance();
        const int fd = playback_.open(block_, 2);
        char control[CMSG_SPACE(sizeof(int))]{};
        Id hello = base_;
        iovec part{&hello, sizeof hello};
        msghdr message{};
        message.msg_iov = &part;
        message.msg_iovlen = 1;
        message.msg_control = control;
        message.msg_controllen = sizeof control;
        auto* c = CMSG_FIRSTHDR(&message);
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        c->cmsg_len = CMSG_LEN(sizeof(int));
        std::copy_n(reinterpret_cast<const char*>(&fd), sizeof fd, reinterpret_cast<char*>(CMSG_DATA(c)));
        sendmsg(peer, &message, MSG_NOSIGNAL);
        close(fd);
        close(peer);
        granted_ = true;
        std::printf("{\"event\":\"granted\"}\n");
    }

    void revoke(const char* reason) {
        playback_.close_streams();
        playback_.reports();
        std::printf("{\"event\":\"ledger\",\"reason\":\"%s\"", reason);
        for (const auto& [key, value] : playback_.status())
            std::printf(",\"%s\":\"%s\"", key.c_str(), value.c_str());
        std::printf("}\n");
        playback_.disconnect();
        granted_ = false;
        if (segment_.active) end_segment(false);
    }

    void end_segment(bool complete) {
        segment_.active = false;
        std::printf("{\"event\":\"segment_end\",\"name\":\"%s\",\"complete\":%s,\"at\":%lu}\n",
                    segment_.name.c_str(), complete ? "true" : "false", mono());
    }

    void deliver(unsigned i) {
        const unsigned frames = i ? mono_frames : media_frames;
        auto& sent = segment_.sent[i];
        while (sent * period(i) < segment_.length && playback_.available(i)) {
            const Id phone = segment_.start + sent * period(i);
            const Id due = phone + late_[(trace_at_ + sent * period(i) / period(0)) % late_.size()];
            const Id arrival = mono();
            if (arrival < due) return;
            std::vector<std::byte> pcm;
            for (unsigned n = 0; n < frames; ++n) {
                for (unsigned c = 0; c < channels(i + 1); ++c) {
                    const auto value = static_cast<std::uint16_t>(marker(i + 1, position_[i] + n, c));
                    pcm.push_back(static_cast<std::byte>(value & 255));
                    pcm.push_back(static_cast<std::byte>(value >> 8));
                }
            }
            managed::p::MessageView view{};
            view.header.channel = managed::roles[i];
            // Keep the exact position; whole microseconds per packet would not add up.
            const Id us = (segment_.start - base_) / 1000 + sent * frames * 1'000'000 / (rate / up(i + 1));
            view.header.peer_timestamp_us = us;
            view.payload = pcm;
            if (!playback_.submit(view, {managed::roles[i], 0, ++credit_, 0})) return;
            const auto [epoch, end] = playback_.admitted(i);
            packets_.add({i + 1, frames, position_[i], epoch, end - frames, 1 + (us - knot_) * 1000, phone, arrival},
                         segment_.name);
            position_[i] += frames;
            ++sent;
        }
    }

    void advance() {
        const Id now = mono() - base_;
        playback_.timeline.advance(now - now_);
        now_ = now;
    }

    void tick() {
        advance();
        playback_.reports();
        if (granted_ && !playback_.healthy()) {
            const auto fields = playback_.status();
            revoke(fields.contains("fault") ? fields.at("fault").c_str() : "disconnected");
        }
        const bool stalled = mono() < stalled_until_;
        if (granted_ && !stalled) {
            playback_.replenish([](auto) { return true; });
            if (segment_.active) {
                bool left = false;
                for (unsigned i = 0; i < 3; ++i) {
                    if (!(segment_.mask >> i & 1)) continue;
                    deliver(i);
                    left |= segment_.sent[i] * period(i) < segment_.length;
                }
                if (!left && !segment_.finishing) {
                    for (unsigned i = 0; i < 3; ++i) playback_.finish(i);
                    segment_.finishing = true;
                }
            }
            playback_.pump();
            if (segment_.active && segment_.finishing && playback_.drained(0) && playback_.drained(1) &&
                playback_.drained(2)) end_segment(true);
        }
        if (++tick_ % 2 == 0) {
            managed::Fields fields;
            playback_.timeline.describe(fields, playback_.timeline.refresh());
            const auto told = [&](const char* what) {
                const auto& selected = fields.at("route");
                return selected != "0" && fields.at("route." + selected + "." + what) != "unknown";
            };
            const unsigned known = (told("scheduled") ? 1u : 0u) | (told("observed") ? 2u : 0u);
            const Id now = mono();
            if (known != known_) states_.add({now, known & 1, known >> 1}), known_since_ = now;
            known_ = known;
            // A fault proves nothing unless both were known when it came.
            if (armed_ && known == 3 && now - known_since_ >= 100 * ms) {
                armed_ = false;
                std::printf("{\"event\":\"armed\"}\n");
            }
        }
        std::fflush(stdout);
    }

    void command(const std::string& line) {
        std::istringstream words(line);
        std::string verb;
        words >> verb;
        if (verb == "segment") {
            trace_at_ += segment_.length / period(0);
            segment_ = {};
            unsigned length = 0;
            words >> segment_.name >> segment_.mask >> length;
            segment_.start = mono() + 100 * ms;
            segment_.length = length * ms;
            segment_.active = true;
            const Id knot = (segment_.start - base_) / 1000 - 1;
            playback_.timeline.calibrate(knot, 1'000'000);
            if (!knot_) knot_ = knot;
            std::printf("{\"event\":\"segment_start\",\"name\":\"%s\",\"at\":%lu}\n", segment_.name.c_str(), mono());
        } else if (verb == "stall") {
            unsigned length = 0;
            words >> length;
            const Id now = mono();
            stalled_until_ = now + length * ms;
            std::printf("{\"event\":\"stall\",\"at\":%lu,\"until\":%lu}\n", now, stalled_until_);
        } else if (verb == "arm") {
            armed_ = true;
        } else if (verb == "quit") {
            if (granted_) revoke("session_end");
            loop_.quit();
        }
    }

public:
    Source(const std::string& dir, bool pipewire, const std::string& trace, unsigned window, unsigned block, bool usb)
        : dir_(dir), pipewire_(pipewire), window_(window), block_(block), playback_(window),
          packets_(dir + "/packets.csv"), timeline_(dir + "/timeline.csv"), states_(dir + "/states.csv") {
        load(trace, usb);
        playback_.before_report = [this] { advance(); };  // it may be newer than this tick
        playback_.timeline.changed = [this](Id kind, Id route, const managed::Range& r) {
            const auto at = [&](Id t) { return kind == 1 || kind == 2 ? base_ + t : 0; };
            timeline_.add({mono(), kind, route, at(r.until), r.first, r.end, at(r.start + r.delay), at(r.stop + r.delay)});
        };
    }

    int run() {
        sockaddr_un address{};
        address.sun_family = AF_UNIX;
        const auto path = dir_ + "/aa.sock";
        path.copy(address.sun_path, sizeof address.sun_path - 1);
        listener_ = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
        if (bind(listener_, reinterpret_cast<sockaddr*>(&address), sizeof address) || listen(listener_, 1)) return 1;
        if (pipewire_) open_carriers();
        loop_.readable(listener_, [this] { grant(); });
        loop_.commands([this](const auto& line) { command(line); });
        loop_.every(2 * ms, [this] { tick(); });
        std::printf("{\"event\":\"ready\"}\n");
        std::fflush(stdout);
        loop_.run();
        std::fflush(stdout);
        const bool saved = packets_.close() & timeline_.close() & states_.close();
        return saved ? 0 : 1;
    }
};
} // namespace

int source(const std::string& dir, bool pipewire, const std::string& trace, unsigned window, unsigned block, bool usb) {
    return Source(dir, pipewire, trace, window, block, usb).run();
}
} // namespace bench
