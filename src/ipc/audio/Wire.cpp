// SPDX-License-Identifier: GPL-3.0-or-later
#include <aa/ipc/AudioChannel.hpp>
#include <algorithm>

namespace aa::ipc::audio {
namespace {
bool valid(const Block &b, U32 payload) {
    if (!valid_role(b.role) || !b.sequence || !b.stream || b.flags > 3)
        return false;
    if (b.kind == end)
        return !b.flags && !b.frames && !b.delivery && !b.epoch && !b.content && !b.phone_us &&
               !b.span && b.reason >= 1 && b.reason <= 5 && b.samples.empty();
    if (!b.delivery || b.reason || bool(b.flags & 1) != bool(b.epoch) || (!b.epoch && b.content))
        return false;
    if (b.kind == start)
        return !b.frames && !b.first && !b.span && !(b.flags & 2) && b.samples.empty() &&
               (!b.epoch || b.phone_us);
    // Both ends of a split are rounded down, after rounding the delivery.
    const auto nominal = b.frames * 1000 * ms / rate(b.role);
    const auto tolerance = nominal / 200 + 2;
    if (b.epoch && (b.span + tolerance < nominal || b.span > nominal + tolerance))
        return false;
    return b.kind == pcm && b.frames && b.frames <= largest(b.role) &&
           b.samples.size() == b.frames * (b.role == 1 ? 4U : 2U) && b.samples.size() <= payload &&
           bool(b.epoch) == bool(b.span) && b.content <= UINT64_MAX - b.span &&
           b.first <= UINT64_MAX - b.frames;
}
bool valid(const Attach &a, U32 payload) {
    return a.payload == payload && a.sequence == 1 && a.incarnation && a.grant && a.session;
}
bool lifetime(U64 at, U64 until) { return until > at && until - at <= 100 * ms; }
bool valid(const Position &p, U32) {
    if (!valid_role(p.role) || !p.sequence || !p.stream || p.flags > 3 ||
        p.presented > p.received || p.unknown > p.received - p.presented ||
        p.cancelled > p.received - p.presented - p.unknown)
        return false;
    if ((p.flags & 2) && p.received != p.presented + p.unknown + p.cancelled)
        return false;
    return p.flags & 1 ? p.route && p.presented && lifetime(p.at, p.until) : !p.at && !p.until;
}
bool valid(const Schedule &s, U32) {
    if (!valid_role(s.role) || !s.sequence || !lifetime(s.sampled, s.until) || s.count > 8 ||
        s.more > 1)
        return false;
    if (!s.count)
        return !s.epoch && !s.more && s.reason >= 1 && s.reason <= 6;
    if (!s.route || !s.epoch || s.reason)
        return false;
    Segment prev{};
    for (auto x : std::span(s.segments).first(s.count)) {
        if (x.from < prev.to || x.speaker_from < prev.speaker_to || x.to <= x.from ||
            x.speaker_to <= x.speaker_from)
            return false;
        auto c = x.to - x.from, d = x.speaker_to - x.speaker_from;
        if (c > 5000 * ms || d > 5000 * ms || 10 * d < 9 * c || 10 * d > 11 * c)
            return false;
        prev = x;
    }
    return true;
}

// The same ordered list of unsigned fields drives both directions. Constants
// (including reserved bytes) are checked on input.
struct Wire {
    Bytes in;
    std::vector<Byte> out;
    size_t offset{};
    bool ok{true};
    template <class T> void field(T &v) {
        if (in.empty()) {
            for (size_t i = 0; i < sizeof(T); ++i)
                out.push_back(static_cast<Byte>(v >> (8 * i)));
        } else {
            if (offset + sizeof(T) > in.size()) {
                ok = false;
                return;
            }
            U64 n = 0;
            for (size_t i = 0; i < sizeof(T); ++i)
                n |= U64(in[offset++]) << (8 * i);
            v = static_cast<T>(n);
        }
    }
    template <class... T> void fields(T &...values) { (field(values), ...); }
    template <class T> void fixed(T expected) {
        auto value = expected;
        field(value);
        ok &= value == expected;
    }
    void layout(Block &b) {
        fields(b.kind, b.role, b.flags);
        fixed(rate(b.role));
        fixed(std::uint16_t(b.role == 1 ? 2 : 1));
        fixed(std::uint16_t(16));
        fields(b.frames, b.sequence, b.stream, b.delivery, b.first, b.epoch, b.content, b.phone_us,
               b.reason, b.span);
        if (in.empty())
            out.insert(out.end(), b.samples.begin(), b.samples.end());
        else {
            b.samples = in.subspan(offset);
            offset = in.size();
        }
    }
    void layout(Attach &a) {
        fixed(Byte(16));
        fixed(std::uint16_t(0));
        fields(a.payload, a.sequence, a.incarnation, a.grant, a.session);
        fixed(U64(0));
    }
    void layout(Position &p) {
        fixed(Byte(17));
        fields(p.role, p.flags, p.route, p.sequence, p.stream, p.received, p.presented, p.cancelled,
               p.generation, p.at, p.until, p.unknown);
    }
    void layout(Schedule &s) {
        fixed(Byte(18));
        fields(s.role, s.count, s.route, s.sequence, s.generation, s.epoch, s.sampled, s.until,
               s.reason, s.more, s.delay);
        if (s.count > 8) {
            ok = false;
            return;
        }
        for (auto &x : std::span(s.segments).first(s.count))
            fields(x.from, x.to, x.speaker_from, x.speaker_to);
    }
};
} // namespace
bool valid_record(const Record &r, U32 payload) {
    return payload_ok(payload) && std::visit([&](const auto &x) { return valid(x, payload); }, r);
}
std::vector<Byte> encode(const Record &r, U32 payload) {
    Wire w{};
    if (payload_ok(payload))
        std::visit(
            [&](auto x) {
                if (valid(x, payload)) {
                    w.fixed(Byte(3));
                    w.layout(x);
                }
            },
            r);
    return w.out;
}
std::optional<Record> decode(Bytes bytes, U32 payload) {
    if (!payload_ok(payload) || bytes.size() < 2 || bytes.size() > 8272)
        return {};
    Record r;
    switch (bytes[1]) {
    case start:
    case pcm:
    case end:
        r = Block{};
        break;
    case 16:
        r = Attach{};
        break;
    case 17:
        r = Position{};
        break;
    case 18:
        r = Schedule{};
        break;
    default:
        return {};
    }
    Wire w{bytes, {}};
    w.fixed(Byte(3));
    if (!std::visit(
            [&](auto &x) {
                w.layout(x);
                return w.ok && w.offset == bytes.size() && valid(x, payload);
            },
            r))
        return {};
    return r;
}
bool Input::accept(const Block &b, U32 payload) {
    if (!payload_ok(payload) || !valid(b, payload) || b.sequence != sequence_ + 1)
        return false;
    auto c = roles_[b.role];
    auto floor = floors_[b.role];
    auto used_elsewhere = [&](U64 Floor::*field, U64 id) {
        for (Byte other = 1; other <= 3; ++other)
            if (other != b.role && floors_[other].*field == id)
                return true;
        return false;
    };
    if (b.kind == start) {
        if (b.epoch &&
            (b.epoch < floor.epoch || (b.epoch == floor.epoch && b.content < floor.content)))
            return false;
        if (c.stream || b.stream <= floor.stream || b.delivery <= floor.delivery ||
            used_elsewhere(&Floor::stream, b.stream) ||
            used_elsewhere(&Floor::delivery, b.delivery))
            return false;
        c = {b.stream, 0, b.delivery, b.epoch, b.content, b.phone_us};
        floor.stream = b.stream;
        floor.delivery = b.delivery;
    } else {
        if (c.stream != b.stream || c.first != b.first)
            return false;
        if (b.kind == end) {
            if (!c.last && b.reason != 2 && b.reason != 3)
                return false;
            if (c.epoch) {
                floor.epoch = c.epoch;
                floor.content = c.content;
            }
            c = {};
        } else {
            if (c.last) {
                if (b.delivery <= floor.delivery || used_elsewhere(&Floor::delivery, b.delivery))
                    return false;
                c.delivery = b.delivery;
                c.phone_us = b.phone_us;
                c.frames = 0;
            }
            if (b.delivery != c.delivery || b.phone_us != c.phone_us || b.epoch != c.epoch ||
                b.content != c.content || c.frames + b.frames > largest(b.role))
                return false;

            c.frames += b.frames;
            c.first += b.frames;
            c.content += b.span;
            c.last = b.flags & 2;
            if (!c.last && c.frames == largest(b.role))
                return false;
            floor.delivery = c.delivery;
        }
    }
    floors_[b.role] = floor;
    roles_[b.role] = c;
    sequence_ = b.sequence;
    return true;
}
} // namespace aa::ipc::audio
