// SPDX-License-Identifier: GPL-3.0-or-later
// Records the monitor of both null sinks, each block with its graph time.
#include "Bench.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <mutex>
#include <utility>

namespace bench {
namespace {
struct Block {
    Id at;
    std::uint32_t sink, frames;
    std::int64_t lag;  // callback time after the graph time
};
struct Tap {
    pw_stream* stream{};
    std::uint32_t sink{};
    Id last{};
};
std::mutex mutex;
std::vector<Block> blocks;
std::vector<std::int16_t> samples;
std::vector<std::pair<Id, Id>> standstills;  // when the graph ran again, and for how long it had not

void process(void* data) {
    auto& tap = *static_cast<Tap*>(data);
    auto* b = pw_stream_dequeue_buffer(tap.stream);
    if (!b) return;
    pw_time time{};
    pw_stream_get_time_n(tap.stream, &time, sizeof time);
    const auto& d = b->buffer->datas[0];
    const auto* in = reinterpret_cast<const float*>(static_cast<const char*>(d.data) + d.chunk->offset);
    const auto count = d.chunk->size / 4;
    const Id now = mono(), before = std::exchange(tap.last, now);
    if (before && now - before > Id{3} * count * 1'000'000'000 / rate) {
        const std::scoped_lock lock(mutex);
        standstills.emplace_back(now, now - before);
    }
    // Silence says nothing, and leaving it out keeps a long run small.
    if (std::any_of(in, in + count, [](float x) { return x != 0; })) {
        const std::scoped_lock lock(mutex);
        // The monitor passes on, in each graph cycle, what the sink took in the
        // cycle before. Measured at two quantum sizes: always exactly one cycle.
        const auto delay = (time.delay + count) * 1'000'000'000 / rate;
        blocks.push_back({static_cast<Id>(time.now - delay), tap.sink, count, static_cast<std::int64_t>(now) - time.now});
        for (unsigned i = 0; i < count; ++i)
            samples.push_back(static_cast<std::int16_t>(std::lrint(in[i] * 32768.0F)));
    }
    pw_stream_queue_buffer(tap.stream, b);
}
} // namespace

int capture(const std::string& dir) {
    Loop loop;
    static std::array<Tap, 2> taps;
    static pw_stream_events events{};
    events.version = PW_VERSION_STREAM_EVENTS;
    events.process = process;
    for (unsigned i = 0; i < 2; ++i) {
        taps[i].sink = i + 1;
        open_stream(taps[i].stream, loop.get(), {"aab-tap-" + std::to_string(i + 1), false, false, rate, 1}, &events, &taps[i]);
    }
    auto* index = std::fopen((dir + "/capture.idx").c_str(), "wb");
    auto* pcm = std::fopen((dir + "/capture.pcm").c_str(), "wb");
    if (!index || !pcm) return 1;
    const auto flush = [&] {
        std::vector<Block> b;
        std::vector<std::int16_t> s;
        {
            const std::scoped_lock lock(mutex);
            b.swap(blocks);
            s.swap(samples);
        }
        return std::fwrite(b.data(), sizeof(Block), b.size(), index) == b.size() &&
               std::fwrite(s.data(), 2, s.size(), pcm) == s.size();
    };
    bool complete = true;
    loop.every(100 * ms, [&] { complete &= flush(); });
    loop.commands([&](const auto& line) { if (line == "quit") loop.quit(); });
    std::printf("{\"event\":\"ready\"}\n");
    std::fflush(stdout);
    loop.run();
    for (auto& tap : taps) pw_stream_destroy(tap.stream);
    complete &= flush();
    for (const auto& [at, length] : standstills)
        std::printf("{\"event\":\"standstill\",\"at\":%lu,\"ms\":%.1f}\n", at, static_cast<double>(length) / 1e6);
    std::fflush(stdout);
    return std::fclose(index) || std::fclose(pcm) || !complete;
}
} // namespace bench
