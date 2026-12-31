// SPDX-License-Identifier: GPL-3.0-or-later
// Finds every 10 ms of every delivery in the capture and takes it out of the
// mix. Whatever is left over was not explained by the deliveries.
#include "Bench.hpp"

#include <algorithm>
#include <cstdlib>
#include <map>

namespace bench {
namespace {
// Both sinks in one timeline, as only one of them plays at a time.
struct Capture {
    struct Block {
        Id at;
        std::uint32_t sink, frames;
        std::int64_t lag;
    };
    std::vector<std::int16_t> pcm;
    std::vector<std::pair<std::size_t, Id>> index;  // first sample of a block, its time
    std::vector<std::pair<std::size_t, std::size_t>> gaps;  // silence, and an empty range at each jump in time
    Id played[2]{};
    std::int64_t worst_lag{};

    bool load(const std::string& dir) {
        auto* blocks = std::fopen((dir + "/capture.idx").c_str(), "rb");
        auto* samples = std::fopen((dir + "/capture.pcm").c_str(), "rb");
        if (!blocks || !samples) return false;
        for (Block b; std::fread(&b, sizeof b, 1, blocks) == 1;) {
            const auto old = pcm.size();
            const bool jump = index.empty() || b.at > index.back().second + (old - index.back().first) * 1'000'000'000 / rate + ms;
            if (jump && (gaps.empty() || gaps.back().second != old)) gaps.emplace_back(old, old);
            index.emplace_back(old, b.at);
            pcm.resize(old + b.frames);
            if (std::fread(&pcm[old], 2, b.frames, samples) != b.frames) return false;
            for (auto i = old; i < pcm.size(); ++i) {
                if (pcm[i]) continue;
                if (gaps.back().second != i) gaps.emplace_back(i, i);
                gaps.back().second = i + 1;
            }
            played[(b.sink - 1) & 1] += b.frames;
            worst_lag = std::max(worst_lag, b.lag);
        }
        std::fclose(blocks);
        std::fclose(samples);
        return true;
    }
    Id time(std::size_t i) const {
        const auto it = std::prev(std::upper_bound(index.begin(), index.end(), i,
            [](std::size_t value, const auto& entry) { return value < entry.first; }));
        return it->second + (i - it->first) * 1'000'000'000 / rate;
    }
    std::size_t near(Id at) const {
        const auto it = std::lower_bound(index.begin(), index.end(), at,
            [](const auto& entry, Id value) { return entry.second < value; });
        return it == index.end() ? pcm.size() : it->first;
    }
};

struct Slice {
    unsigned role;
    Id position, content, phone, arrival;
    unsigned frames;  // at the role's rate
};
struct Piece {
    std::size_t at, from, to;  // slice samples [from, to) play at capture sample `at`
};

std::vector<int> samples(const Slice& s) {
    std::vector<int> out;
    for (unsigned n = 0; n < s.frames; ++n) out.insert(out.end(), up(s.role), marker(s.role, s.position + n));
    return out;
}

// Where `size` samples play from `at` on. Playback stops at a gap and goes on
// after it, but not beyond `last`.
std::vector<Piece> follow(const Capture& c, std::size_t at, std::size_t size, std::size_t last) {
    std::vector<Piece> out;
    auto gap = std::lower_bound(c.gaps.begin(), c.gaps.end(), at,
        [](const auto& entry, std::size_t value) { return entry.second <= value && entry.first < value; });
    for (std::size_t from = 0; from < size;) {
        if (gap != c.gaps.end() && gap->first <= at) {
            at = std::max(at, gap->second);
            ++gap;
            continue;
        }
        const auto end = std::min({at + size - from, last, gap == c.gaps.end() ? last : gap->first});
        if (end <= at) break;
        out.push_back({at, from, from + end - at});
        from += end - at;
        at = end;
    }
    return out;
}

// About 1 where the samples play and about 0 elsewhere.
double likeness(const Capture& c, const std::vector<int>& slice, const std::vector<Piece>& pieces) {
    if (pieces.empty() || pieces.back().to < slice.size()) return 0;
    long sum = 0;
    for (const auto& p : pieces)
        for (auto i = p.from; i < p.to; ++i) sum += long{slice[i]} * c.pcm[p.at + i - p.from];
    return static_cast<double>(sum) / slice[0] / slice[0] / static_cast<double>(slice.size());
}
} // namespace

int locate(const std::string& dir) {
    Capture c;
    auto* packets = std::fopen((dir + "/packets.csv").c_str(), "r");
    auto* out = std::fopen((dir + "/slices.csv").c_str(), "w");
    if (!c.load(dir) || !packets || !out) return 1;

    std::map<std::pair<std::string, unsigned>, std::vector<Slice>> streams;
    std::vector<std::pair<std::string, Id>> segments;  // name and first arrival
    char name[64];
    unsigned role, frames;
    for (Id position, content, phone, arrival;
         std::fscanf(packets, "%63[^,],%u,%u,%lu,%lu,%lu,%lu\n", name, &role, &frames, &position, &content, &phone,
                     &arrival) == 7;) {
        if (segments.empty() || segments.back().first != name) segments.emplace_back(name, arrival);
        const unsigned step = 480 / up(role);
        for (unsigned at = 0, size = 0; at < frames; at += size) {
            size = frames - at < 2 * step ? frames - at : step;
            const Id offset = Id{at} * up(role) * 1'000'000'000 / rate;
            streams[{name, role}].push_back({role, position + at, content + offset, phone + offset, arrival + offset, size});
        }
    }

    for (const auto& [key, slices] : streams) {
        // A segment has played out, or its consumer is dead, before the next one arrives.
        const auto after = std::next(std::find_if(segments.begin(), segments.end(),
            [&](const auto& entry) { return entry.first == key.first; }));
        const auto last = after == segments.end() ? c.pcm.size() : c.near(after->second);
        std::size_t next = 0;
        bool playing = false;
        for (const auto& s : slices) {
            const auto slice = samples(s);
            auto pieces = playing ? follow(c, next, slice.size(), last) : std::vector<Piece>{};
            // The end of a killed consumer cuts its last slice short.
            const bool cut = !pieces.empty() && pieces.back().to < slice.size();
            if (!cut && likeness(c, slice, pieces) < 0.5) {
                double best = 0.5;
                pieces.clear();
                const auto end = std::min(last, c.near(s.arrival + 2500 * ms));
                for (auto at = c.near(s.arrival - 50 * ms); at < end; ++at) {
                    auto there = follow(c, at, slice.size(), last);
                    if (const auto like = likeness(c, slice, there); like > best) best = like, pieces = std::move(there);
                }
            }
            std::size_t heard = 0;
            for (const auto& p : pieces) {
                heard += p.to - p.from;
                for (auto i = p.from; i < p.to; ++i)
                    c.pcm[p.at + i - p.from] = static_cast<std::int16_t>(c.pcm[p.at + i - p.from] - slice[i]);
                next = p.at + p.to - p.from;
            }
            playing |= heard != 0;
            std::fprintf(out, "%s,%u,%u,%lu,%lu,%lu,%lu,%lu\n", key.first.c_str(), s.role, s.frames, heard / up(s.role),
                         s.content, s.phone, s.arrival, heard ? c.time(pieces[0].at) : 0);
        }
    }
    const auto left = std::count_if(c.pcm.begin(), c.pcm.end(), [](int x) { return std::abs(x) > 4; });
    std::fclose(out);
    std::printf("{\"event\":\"located\",\"captured_samples\":[%lu,%lu],\"unexplained_samples\":%ld,"
                "\"worst_callback_lag_ms\":%.3f}\n", c.played[0], c.played[1], left, static_cast<double>(c.worst_lag) / 1e6);
    return 0;
}
} // namespace bench
