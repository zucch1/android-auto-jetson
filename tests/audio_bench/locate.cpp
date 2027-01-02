// SPDX-License-Identifier: GPL-3.0-or-later
// Finds every 10 ms of every delivery in the capture, in both channels, and
// takes it out of the mix. Whatever is left was not explained by the
// deliveries. One segment is in memory at a time.
#include "Bench.hpp"

#include <sys/resource.h>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <map>
#include <optional>
#include <tuple>
#include <utility>

namespace bench {
namespace {
// Both sinks in one timeline, as only one of them plays at a time.
struct Capture {
    struct Entry {
        std::size_t first;  // first frame of a block
        Id at;
        unsigned sink;
    };
    std::vector<std::int16_t> pcm;  // left and right
    std::vector<Entry> index;
    std::vector<std::pair<std::size_t, std::size_t>> gaps;  // silence, and an empty range at each jump in time
    Id played[2]{};
    std::int64_t worst_lag{};
    std::FILE *blocks, *samples;
    std::optional<Block> next;

    explicit Capture(const std::string& dir)
        : blocks(std::fopen((dir + "/capture.idx").c_str(), "rb")),
          samples(std::fopen((dir + "/capture.pcm").c_str(), "rb")) {}

    std::size_t size() const { return pcm.size() / 2; }

    // Everything up to `end`.
    bool load(Id end) {
        pcm.clear();
        index.clear();
        gaps.clear();
        for (;;) {
            Block b;
            if (!next && std::fread(&b, sizeof b, 1, blocks) == 1) next = b;
            if (!next || next->at >= end) break;
            b = *std::exchange(next, {});
            const auto old = size();
            const bool jump = index.empty() || b.at > index.back().at + (old - index.back().first) * 1'000'000'000 / rate + 1'000'000'000 / rate / 2;
            if (jump && (gaps.empty() || gaps.back().second != old)) gaps.emplace_back(old, old);
            index.push_back({old, b.at, b.sink});
            pcm.resize(2 * (old + b.frames));
            if (std::fread(&pcm[2 * old], 4, b.frames, samples) != b.frames) return false;
            for (auto i = old; i < size(); ++i) {
                if (pcm[2 * i] || pcm[2 * i + 1]) continue;
                if (gaps.empty() || gaps.back().second != i) gaps.emplace_back(i, i);
                gaps.back().second = i + 1;
            }
            played[(b.sink - 1) & 1] += b.frames;
            worst_lag = std::max(worst_lag, b.lag);
        }
        return true;
    }
    const Entry& block(std::size_t i) const {
        return *std::prev(std::upper_bound(index.begin(), index.end(), i,
            [](std::size_t value, const auto& entry) { return value < entry.first; }));
    }
    Id time(std::size_t i) const { return block(i).at + (i - block(i).first) * 1'000'000'000 / rate; }
    std::size_t remaining(std::size_t i) const {
        const auto* after = &block(i) + 1;
        return (after == index.data() + index.size() ? size() : after->first) - i;
    }
    std::size_t near(Id at) const {
        const auto it = std::lower_bound(index.begin(), index.end(), at,
            [](const auto& entry, Id value) { return entry.at < value; });
        return it == index.end() ? size() : it->first;
    }
};

struct Slice {
    unsigned role;
    Id position, epoch, first, content, phone, arrival;
    unsigned frames;  // at the role's rate
    Id at{};
    unsigned sink{};
    std::array<std::size_t, 2> heard{};
};
struct Piece {
    std::size_t at, from, to;  // slice samples [from, to) play at capture frame `at`
};
struct Silence {
    Id from, to;
    unsigned before, after;  // the sinks
};

std::vector<int> samples(const Slice& s, unsigned channel) {
    std::vector<int> out;
    for (unsigned n = 0; n < s.frames; ++n) out.insert(out.end(), up(s.role), marker(s.role, s.position + n, channel));
    return out;
}

// Where `size` frames play from `at` on. Playback stops at a gap and goes on after it.
std::vector<Piece> follow(const Capture& c, std::size_t at, std::size_t size) {
    std::vector<Piece> out;
    auto gap = std::lower_bound(c.gaps.begin(), c.gaps.end(), at,
        [](const auto& entry, std::size_t value) { return entry.second <= value && entry.first < value; });
    for (std::size_t from = 0; from < size;) {
        if (gap != c.gaps.end() && gap->first <= at) {
            at = std::max(at, gap->second);
            ++gap;
            continue;
        }
        const auto end = std::min(at + size - from, gap == c.gaps.end() ? c.size() : gap->first);
        if (end <= at) break;
        out.push_back({at, from, from + end - at});
        from += end - at;
        at = end;
    }
    return out;
}

// About 1 where the samples play in this channel and about 0 elsewhere.
double likeness(const Capture& c, const std::vector<int>& slice, unsigned channel, const std::vector<Piece>& pieces) {
    if (pieces.empty()) return 0;
    long sum = 0;
    for (const auto& p : pieces)
        for (auto i = p.from; i < p.to; ++i) sum += long{slice[i]} * c.pcm[2 * (p.at + i - p.from) + channel];
    return static_cast<double>(sum) / slice[0] / slice[0] / static_cast<double>(pieces.back().to);
}

// A lone channel is enough to find a slice. Each one is then judged by itself.
void find(Capture& c, const std::vector<Slice>& slices, std::vector<Slice>& all) {
    std::size_t next = 0;
    bool playing = false;
    for (auto& s : slices) {
        const std::array slice{samples(s, 0), samples(s, 1)};
        const auto size = slice[0].size();
        const auto best_of = [&](const auto& there) {
            return std::max(likeness(c, slice[0], 0, there), likeness(c, slice[1], 1, there));
        };
        auto pieces = playing ? follow(c, next, size) : std::vector<Piece>{};
        // The end of a killed consumer can leave too few samples to compare. Take
        // them as they follow: a wrong guess leaves samples that nothing explains.
        const bool cut = !pieces.empty() && pieces.back().to < size;
        if (!cut && best_of(pieces) < 0.5) {
            double best = 0.5;
            pieces.clear();
            const auto end = c.near(s.arrival + 2500 * ms);
            for (auto at = c.near(s.arrival - 50 * ms); at < end; ++at) {
                auto there = follow(c, at, size);
                if (there.empty() || there.back().to < size) break;
                if (const auto like = best_of(there); like > best) best = like, pieces = std::move(there);
            }
        }
        // Correlation needs long markers. Keep every continuous piece, even
        // one repeat of a mono sample. All positions below count output frames.
        const bool left = cut || likeness(c, slice[0], 0, pieces) >= 0.5;
        const bool right = cut || likeness(c, slice[1], 1, pieces) >= 0.5;
        const auto emit = [&](std::size_t from, std::size_t count, std::size_t at) {
            auto part = s;
            part.first = s.first * up(s.role) + from;
            part.frames = static_cast<unsigned>(count);
            const Id offset = from * 1'000'000'000 / rate;
            part.content += offset;
            part.phone += offset;
            if (at < c.size()) {
                part.at = c.time(at);
                part.sink = c.block(at).sink;
                part.heard = {left ? count : 0, right ? count : 0};
                for (unsigned ch = 0; ch < 2; ++ch)
                    for (std::size_t i = 0; i < part.heard[ch]; ++i) {
                        auto& sample = c.pcm[2 * (at + i) + ch];
                        sample = static_cast<std::int16_t>(sample - slice[ch][from + i]);
                    }
            }
            all.push_back(part);
        };
        for (const auto& p : pieces) {
            for (auto i = p.from; i < p.to;) {
                const auto at = p.at + i - p.from;
                const auto n = std::min(p.to - i, c.remaining(at));
                emit(i, n, at);
                i += n;
            }
        }
        const auto found = pieces.empty() ? 0 : pieces.back().to;
        if (found < size) emit(found, size - found, c.size());
        if (pieces.empty()) continue;
        next = pieces.back().at + pieces.back().to - pieces.back().from;
        playing = true;
    }
}
} // namespace

int locate(const std::string& dir) {
    Capture c(dir);
    auto* packets = std::fopen((dir + "/packets.csv").c_str(), "r");
    auto* out = std::fopen((dir + "/slices.csv").c_str(), "w");
    if (!c.blocks || !c.samples || !packets || !out) return 1;

    struct Packet {
        std::string segment;
        Slice whole;
    };
    const auto read = [&]() -> std::optional<Packet> {
        char name[64];
        Slice s{};
        if (std::fscanf(packets, "%63[^,],%u,%u,%lu,%lu,%lu,%lu,%lu,%lu\n", name, &s.role, &s.frames, &s.position,
                        &s.epoch, &s.first, &s.content, &s.phone, &s.arrival) != 9) return {};
        return Packet{name, s};
    };
    long unexplained = 0;
    std::printf("{\"event\":\"located\",\"segments\":[");
    for (auto packet = read(); packet;) {
        const auto name = packet->segment;
        std::map<unsigned, std::vector<Slice>> roles;
        for (; packet && packet->segment == name; packet = read()) {
            const auto& whole = packet->whole;
            const unsigned step = 480 / up(whole.role);
            for (unsigned at = 0, size = 0; at < whole.frames; at += size) {
                size = whole.frames - at < 2 * step ? whole.frames - at : step;
                const Id offset = Id{at} * up(whole.role) * 1'000'000'000 / rate;
                auto s = whole;
                s.position += at, s.first += at, s.content += offset, s.phone += offset;
                s.frames = size;
                roles[whole.role].push_back(s);
            }
        }
        // A segment has played out, or its consumer is dead, before the next one arrives.
        if (!c.load(packet ? packet->whole.arrival : UINT64_MAX)) return 1;
        std::vector<Silence> silences;
        Id from = 0, to = 0;
        for (const auto& [begin, end] : c.gaps) {
            if (begin && end < c.size())
                silences.push_back({c.time(begin - 1) + 1'000'000'000 / rate, c.time(end), c.block(begin - 1).sink,
                                    c.block(end).sink});
        }
        if (c.size()) {
            const auto head = c.gaps.front().first == 0 ? c.gaps.front().second : 0;
            const auto tail = c.gaps.back().second == c.size() ? c.gaps.back().first : c.size();
            if (head < tail) from = c.time(head), to = c.time(tail - 1) + 1'000'000'000 / rate;
        }
        std::vector<Slice> all;
        for (auto& [role, slices] : roles) {
            find(c, slices, all);
            slices = {};
        }
        std::sort(all.begin(), all.end(), [](const auto& a, const auto& b) {
            return std::tuple(a.at, a.role, a.first) < std::tuple(b.at, b.role, b.first);
        });
        for (const auto& s : all) {
            std::fprintf(out, "%s,%u,%lu,%lu,%u,%lu,%lu,%lu,%lu,%lu,%u,%lu\n", name.c_str(), s.role, s.epoch, s.first, s.frames,
                         s.heard[0], s.heard[1], s.content, s.phone, s.arrival, s.sink, s.at);
        }
        unexplained += std::count_if(c.pcm.begin(), c.pcm.end(), [](int x) { return std::abs(x) > 4; });
        std::printf("{\"name\":\"%s\",\"from\":%lu,\"to\":%lu,\"silences\":[", name.c_str(), from, to);
        for (std::size_t i = 0; i < silences.size(); ++i)
            std::printf("%s[%lu,%lu,%u,%u]", i ? "," : "", silences[i].from, silences[i].to, silences[i].before,
                        silences[i].after);
        std::printf("]}%s", packet ? "," : "");
    }
    rusage usage{};
    getrusage(RUSAGE_SELF, &usage);
    std::printf("],\"captured_frames\":[%lu,%lu],\"unexplained_samples\":%ld,\"worst_callback_lag_ms\":%.3f,"
                "\"peak_mb\":%ld}\n", c.played[0], c.played[1], unexplained, static_cast<double>(c.worst_lag) / 1e6,
                usage.ru_maxrss / 1024);
    return std::fclose(out) != 0;
}
} // namespace bench
