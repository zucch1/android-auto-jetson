// SPDX-License-Identifier: GPL-3.0-or-later
// Shared parts of the test-only audio transport bench. bench.py runs it.
#pragma once

#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>

#include <cstdint>
#include <cstdio>
#include <ctime>
#include <functional>
#include <string>
#include <vector>

namespace bench {
using Id = std::uint64_t;
constexpr Id ms = 1'000'000;
constexpr unsigned rate = 48000;  // the output
constexpr unsigned header_size = 96;  // tests/managed_audio record, version 2
constexpr unsigned block_size = 8192;
constexpr std::uint32_t record_meta = 0x4141;  // private SPA metadata: one record header

// Output frames per role frame. Media is 48 kHz stereo, the others 16 kHz mono.
constexpr unsigned up(unsigned role) { return role == 1 ? 1 : 3; }
constexpr unsigned channels(unsigned role) { return role == 1 ? 2 : 1; }

inline Id mono() {
    timespec t{};
    clock_gettime(CLOCK_MONOTONIC, &t);
    return static_cast<Id>(t.tv_sec) * 1'000'000'000 + static_cast<Id>(t.tv_nsec);
}

// Every sample of a role is a marker: +-amplitude chosen by its position. Any
// 10 ms can therefore be found in the mixed capture, and nothing can be lost
// between markers. The amplitudes differ so that no mix of roles is ever zero.
constexpr int amplitude(unsigned role) { return role == 1 ? 3000 : role == 2 ? 2900 : 2700; }
// Media differs between left and right, so a silent or swapped channel shows.
inline int marker(unsigned role, Id position, unsigned channel) {
    Id x = position * 8 + role + (channel && role == 1 ? 4 : 0) + 0x9e3779b97f4a7c15ull;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
    return (x >> 40) & 1 ? amplitude(role) : -amplitude(role);
}

inline Id word(const std::byte* p, unsigned width = 8) {
    Id value = 0;
    for (unsigned i = 0; i < width; ++i) value |= std::to_integer<Id>(p[i]) << (8 * i);
    return value;
}

// One PipeWire main loop with callbacks for time, descriptors and wake-ups.
class Loop {
    pw_main_loop* loop_ = pw_main_loop_new(nullptr);

public:
    pw_loop* get() const { return pw_main_loop_get_loop(loop_); }
    void run() { pw_main_loop_run(loop_); }
    void quit() { pw_main_loop_quit(loop_); }
    // The callbacks live as long as the process.
    void every(Id period, std::function<void()> call) {
        auto* source = pw_loop_add_timer(get(), [](void* data, Id) {
            (*static_cast<std::function<void()>*>(data))();
        }, new std::function<void()>(std::move(call)));
        timespec t{0, static_cast<long>(period)};
        pw_loop_update_timer(get(), source, &t, &t, false);
    }
    spa_source* readable(int fd, std::function<void()> call) {
        return pw_loop_add_io(get(), fd, SPA_IO_IN | SPA_IO_HUP, false, [](void* data, int, std::uint32_t) {
            (*static_cast<std::function<void()>*>(data))();
        }, new std::function<void()>(std::move(call)));
    }
    spa_source* wake(std::function<void()> call) {
        return pw_loop_add_event(get(), [](void* data, Id) {
            (*static_cast<std::function<void()>*>(data))();
        }, new std::function<void()>(std::move(call)));
    }
    // Commands from bench.py, one per line. The end of the pipe is "quit".
    void commands(std::function<void(const std::string&)> call);
};

// One block of the capture file's index. The samples are stereo, 16 bit.
struct Block {
    Id at;
    std::uint32_t sink, frames;
    std::int64_t lag;  // callback time after the graph time
};

struct StreamSpec {
    std::string name;
    bool output{}, carrier{};  // a carrier passes S16 records through untouched
    unsigned rate{}, channels{};
};
// Sets `slot` before connecting, because the first callbacks come during the call.
void open_stream(pw_stream*& slot, pw_loop* loop, const StreamSpec& spec, const pw_stream_events* events, void* data);
// A carrier's buffers and metadata, once its format is known.
void carrier_params(pw_stream* stream, const spa_pod* format);

int source(const std::string& dir, bool pipewire, const std::string& trace, unsigned window, unsigned block, bool usb);
int consumer(const std::string& dir, bool pipewire, unsigned depth_ms, const std::string& inject);
int capture(const std::string& dir);
int locate(const std::string& dir);
int render(const std::string& dir, bool mute_right);
} // namespace bench
