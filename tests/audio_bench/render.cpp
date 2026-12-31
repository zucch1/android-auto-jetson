// SPDX-License-Identifier: GPL-3.0-or-later
// Writes the capture a perfect mixer would leave for played.csv, a list of
// role,frames,position,at,sink in time order. test_judge.py starts from it.
#include "Bench.hpp"

#include <algorithm>
#include <map>

namespace bench {
int render(const std::string& dir, bool mute_right) {
    constexpr unsigned cycle = 1024;
    auto* played = std::fopen((dir + "/played.csv").c_str(), "r");
    auto* index = std::fopen((dir + "/capture.idx").c_str(), "wb");
    auto* pcm = std::fopen((dir + "/capture.pcm").c_str(), "wb");
    if (!played || !index || !pcm) return 1;
    struct Cycle {
        unsigned sink;
        std::vector<std::int16_t> samples;
    };
    std::map<Id, Cycle> cycles;
    Id origin = 0;
    const auto flush = [&](Id until) {
        for (; !cycles.empty() && cycles.begin()->first < until; cycles.erase(cycles.begin())) {
            const auto& [number, c] = *cycles.begin();
            const Block b{origin + number * cycle * 1'000'000'000 / rate, c.sink, cycle, 0};
            std::fwrite(&b, sizeof b, 1, index);
            std::fwrite(c.samples.data(), 2, c.samples.size(), pcm);
        }
    };
    unsigned role, frames, sink;
    for (Id position, at; std::fscanf(played, "%u,%u,%lu,%lu,%u\n", &role, &frames, &position, &at, &sink) == 5;) {
        if (!origin) origin = at;
        const Id start = ((at - origin) * (rate / 1000) + ms / 2) / ms;
        flush(start / cycle);
        for (Id n = 0; n < Id{frames} * up(role); ++n) {
            auto& c = cycles[(start + n) / cycle];
            if (c.samples.empty()) c = {sink, std::vector<std::int16_t>(2 * cycle)};
            for (unsigned channel = 0; channel < (mute_right ? 1u : 2u); ++channel) {
                auto& sample = c.samples[2 * ((start + n) % cycle) + channel];
                sample = static_cast<std::int16_t>(sample + marker(role, position + n / up(role), channel));
            }
        }
    }
    flush(UINT64_MAX);
    return std::fclose(index) || std::fclose(pcm);
}
} // namespace bench
